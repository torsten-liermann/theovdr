/* SPDX-License-Identifier: GPL-2.0-only
 * avgweb – headless VDR 2.8.4 SVDRP plugin for ReelBox AVG II web app.
 *
 * Threading & locking discipline (see plugin/SPERREN.md for full audit):
 * - SVDRP thread: strictly read-and-copy on VDR lists (LTIM, EVTIMER, EVDESC, EPG)
 *   plus lock-free filesystem/JSON formatting. Never touches main-thread-only
 *   globals (cRecordControls, cReplayControl, cControl) and never mutates lists.
 * - MainThreadHook: executes all actions VDR performs on the main thread
 *   (LREC inUse snapshot, DELR, MOVR, CUTR, PLAYR, MARKSR, RESUMER,
 *   NEWT_EV, NEWT, MODT, DELT) with a hard 2-second wait timeout.
 * - Strict VDR lock order: Timers -> Channels -> Recordings -> DeletedRecordings -> Schedules.
 * - Never calls any VDR function that acquires a lock already held by the caller.
 */
#define MUTE_DEPRECATED_MAINTHREADHOOK 1

#include "json_util.h"
#include "timer_match.h"

#include <vdr/channels.h>
#include <vdr/config.h>
#include <vdr/cutter.h>
#include <vdr/epg.h>
#include <vdr/menu.h>
#include <vdr/plugin.h>
#include <vdr/recording.h>
#include <vdr/remote.h>
#include <vdr/shutdown.h>
#include <vdr/status.h>
#include <vdr/thread.h>
#include <vdr/timers.h>
#include <vdr/videodir.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace avgweb {

static constexpr int kDefaultEpgLimit = 64;
static constexpr int kMaxEpgLimit = 100;
static constexpr auto kMainThreadTimeout = std::chrono::milliseconds(2000);
static constexpr auto kMainThreadPollSlice = std::chrono::milliseconds(50);
static constexpr auto kTrackedJobTTL = std::chrono::seconds(60);
static constexpr size_t kMaxTrackedJobs = 64;

static std::string JsonError(const char *code, const std::string &msg, bool requiresConfirm = false,
                             int inUse = 0, const std::string &reason = "",
                             const std::string &editedFileName = "",
                             uint64_t jobId = 0, bool pending = false)
{
    std::string out;
    JsonObjWriter w(out);
    w.Bool("ok", false);
    w.Str("code", code);
    w.Str("error", msg);
    if (requiresConfirm)
        w.Bool("requiresConfirm", true);
    if (inUse != 0)
        w.Int("inUse", inUse);
    if (!reason.empty())
        w.Str("reason", reason);
    if (!editedFileName.empty())
        w.Str("editedFileName", editedFileName);
    if (pending)
        w.Bool("pending", true);
    if (jobId != 0)
        w.UInt("jobId", jobId);
    w.Close();
    return out;
}

static std::string InUseReason(int mask)
{
    if (mask == 0)
        return "";
    std::string r;
    auto add = [&](const char *s) {
        if (!r.empty())
            r.append(", ");
        r.append(s);
    };
    if (mask & ruTimer)
        add("Aufnahme läuft gerade");
    if (mask & ruReplay)
        add("Wird gerade wiedergegeben");
    if (mask & ruCut)
        add("Wird gerade geschnitten");
    if (mask & ruMove)
        add("Wird gerade verschoben");
    if (mask & ruCopy)
        add("Wird gerade kopiert");
    if (r.empty())
        r = "In Benutzung";
    return r;
}

static bool RecordingHasVideo(const cRecordingInfo *info)
{
    if (!info)
        return true;
    if (info->FrameHeight() > 0)
        return true;
    const cComponents *comps = info->Components();
    if (!comps || comps->NumComponents() == 0)
        return true;
    bool hasAudio = false;
    for (int i = 0; i < comps->NumComponents(); ++i) {
        const tComponent *c = comps->Component(i);
        if (!c)
            continue;
        // ETSI EN 300 468: stream_content 1 (MPEG-2 video), 5 (H.264), 9 (HEVC)
        if (c->stream == 1 || c->stream == 5 || c->stream == 9)
            return true;
        if (c->stream == 2 || c->stream == 4 || c->stream == 6)
            hasAudio = true;
    }
    return !hasAudio;
}

static bool ContainsCaseInsensitive(const char *haystack, const std::string &needleLower)
{
    if (!haystack || !*haystack || needleLower.empty())
        return false;
    std::string h(haystack);
    for (char &c : h)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return h.find(needleLower) != std::string::npos;
}

static std::string ToLowerAscii(const std::string &s)
{
    std::string out = s;
    for (char &c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

static std::string FormatTimerInfoJson(const EventTimerInfo &info)
{
    std::string out;
    JsonObjWriter w(out);
    const char *res = "none";
    const char *act = "record";
    if (info.action == etaDeleteSingle) {
        res = "deletable";
        act = "delete";
    } else if (info.action == etaAmbiguous) {
        res = "mehrdeutig";
        act = "timers";
    } else if (info.action == etaNone) {
        res = "none";
        act = "none";
    }
    w.Str("result", res);
    w.Str("action", act);
    w.Bool("willRecord", info.willRecordFull);
    w.Bool("recording", info.isRecording);
    w.Bool("hasPartial", info.hasPartial);
    w.Bool("hasDisabled", info.hasDisabled);
    w.Int("matchCount", info.matchCount);
    if (info.simpleTimerId > 0) {
        w.Int("timerId", info.simpleTimerId);
        w.Str("timerCheck", info.simpleTimerCheck);
    } else if (info.fullTimerId > 0) {
        w.Int("timerId", info.fullTimerId);
        w.Str("timerCheck", info.fullTimerCheck);
    }
    w.Close();
    return out;
}

static std::string FormatTimerJson(const cTimer *t, const cSchedules *schedules)
{
    std::string out;
    JsonObjWriter w(out);
    w.Int("id", t->Id());
    w.Str("check", TimerCheckLine(t));
    w.UInt("flags", t->Flags());
    w.Bool("active", t->HasFlags(tfActive));
    w.Bool("instant", t->HasFlags(tfInstant));
    w.Bool("vps", t->HasFlags(tfVps));
    w.Bool("recording", t->Recording());
    w.Bool("pattern", t->IsPatternTimer());
    w.Bool("spawned", t->HasFlags(tfSpawned));
    w.Bool("single", t->IsSingleEvent());
    if (t->Channel()) {
        cString cid = t->Channel()->GetChannelID().ToString();
        w.Str("channelId", *cid);
        w.Str("channelName", t->Channel()->Name() ? t->Channel()->Name() : "");
    } else {
        w.Str("channelId", "");
        w.Str("channelName", "");
    }
    cString dayStr = cTimer::PrintDay(t->Day(), t->WeekDays(), true);
    w.Str("day", *dayStr ? *dayStr : "");
    char bufStart[8], bufStop[8];
    std::snprintf(bufStart, sizeof(bufStart), "%04d", t->Start());
    std::snprintf(bufStop, sizeof(bufStop), "%04d", t->Stop());
    w.Str("start", bufStart);
    w.Str("stop", bufStop);
    w.Int("startUnix", static_cast<int64_t>(t->StartTime()));
    w.Int("endUnix", static_cast<int64_t>(t->StopTime()));
    w.Int("priority", t->Priority());
    w.Int("lifetime", t->Lifetime());
    w.Str("file", t->File() ? t->File() : "");
    w.Str("aux", t->Aux() ? t->Aux() : "");

    // Use GetSchedule(tChannelID) (pure read-only; avoids mutating cChannel::schedule under read lock).
    const cEvent *ev = t->Event();
    if (ev && schedules && t->Channel()) {
        const cSchedule *sched = schedules->GetSchedule(t->Channel()->GetChannelID());
        if (sched && ev->Schedule() == sched) {
            std::string evJson;
            JsonObjWriter ew(evJson);
            ew.UInt("eventId", ev->EventID());
            ew.Str("title", ev->Title() ? ev->Title() : "");
            ew.Int("start", static_cast<int64_t>(ev->StartTime()));
            ew.Int("end", static_cast<int64_t>(ev->EndTime()));
            ew.Close();
            w.Raw("event", evJson);
        }
    }
    w.Close();
    return out;
}

static std::string FormatEventJson(const cEvent *ev, const char *chId, const char *chName,
                                   bool withDesc, const EventTimerInfo *timerInfo,
                                   const char *slot = nullptr)
{
    std::string out;
    JsonObjWriter w(out);
    w.UInt("eventId", ev->EventID());
    w.Str("channelId", chId ? chId : "");
    if (chName && *chName)
        w.Str("channelName", chName);
    if (slot && *slot)
        w.Str("slot", slot);
    w.Int("start", static_cast<int64_t>(ev->StartTime()));
    w.Int("duration", static_cast<int64_t>(ev->Duration()));
    w.Int("end", static_cast<int64_t>(ev->EndTime()));
    w.Str("title", ev->Title() ? ev->Title() : "");
    if (ev->ShortText() && *ev->ShortText())
        w.Str("subtitle", ev->ShortText());
    if (withDesc && ev->Description() && *ev->Description())
        w.Str("description", ev->Description());
    if (ev->Vps())
        w.Int("vps", static_cast<int64_t>(ev->Vps()));
    if (timerInfo)
        w.Raw("timer", FormatTimerInfoJson(*timerInfo));
    w.Close();
    return out;
}

struct RecSnapshot {
    std::string fileName;
    int id = 0;
    std::string rawTitle;
    std::string title;
    std::string folder;
    std::string channelId;
    std::string channelName;
    std::string subtitle;
    std::string description;
    time_t start = 0;
    double fps = DEFAULTFRAMESPERSECOND;
    bool isPes = false;
    bool isEdited = false;
    bool hasVideo = true;
    int inUse = 0;
};

struct MarkSpec {
    double seconds = 0.0;
    std::string comment;
};

static std::string FormatMarksArray(const cMarks &marks, double fps)
{
    if (fps <= 0.0)
        fps = DEFAULTFRAMESPERSECOND;
    std::string arr = "[";
    bool first = true;
    for (const cMark *m = marks.First(); m; m = marks.Next(m)) {
        if (!first)
            arr.push_back(',');
        first = false;
        std::string item;
        JsonObjWriter mw(item);
        mw.Int("frame", m->Position());
        double sec = std::round((static_cast<double>(m->Position()) / fps) * 100.0) / 100.0;
        mw.Double("seconds", sec);
        if (m->Comment() && *m->Comment())
            mw.Str("comment", m->Comment());
        mw.Close();
        arr.append(item);
    }
    arr.push_back(']');
    return arr;
}

static bool IsValidNewRecName(const std::string &name)
{
    if (name.empty() || name.size() > 200)
        return false;
    if (name.find('\r') != std::string::npos || name.find('\n') != std::string::npos)
        return false;
    if (name.find("..") != std::string::npos)
        return false;
    return true;
}

enum class JobState { Queued, Running, Done, Canceled };

struct MainJob {
    uint64_t id = 0;
    std::mutex mu;
    std::condition_variable cv;
    JobState state = JobState::Queued;
    std::function<void(int &, std::string &)> fn;
    int replyCode = 554;
    std::string reply;
    std::chrono::steady_clock::time_point finishedAt{};
};

static bool HasCustomSigtermHandler()
{
    struct sigaction sa {};
    if (sigaction(SIGTERM, nullptr, &sa) != 0)
        return false;
    return sa.sa_handler != SIG_DFL && sa.sa_handler != SIG_IGN;
}

static void WakeMainThread()
{
    // kNone | k_Release wakes cRemote::Get(1000) immediately via keyPressed.Broadcast(),
    // while every VDR OSD, Menu and Interface->Wait() ignores k_Release (MESG stays intact).
    if (!cRemote::HasKeys())
        cRemote::Put(eKeys(kNone | k_Release));
}

class cAvgWebStatus : public cStatus {
    std::atomic<uint64_t> &recSeq_;
    std::atomic<uint64_t> &timerSeq_;
protected:
    void Recording(const cDevice *, const char *, const char *, bool) override
    {
        recSeq_.fetch_add(1, std::memory_order_relaxed);
    }
    void Replaying(const cControl *, const char *, const char *, bool) override
    {
        recSeq_.fetch_add(1, std::memory_order_relaxed);
    }
    void MarksModified(const cMarks *) override
    {
        recSeq_.fetch_add(1, std::memory_order_relaxed);
    }
    void TimerChange(const cTimer *, eTimerChange) override
    {
        timerSeq_.fetch_add(1, std::memory_order_relaxed);
    }
public:
    cAvgWebStatus(std::atomic<uint64_t> &recSeq, std::atomic<uint64_t> &timerSeq)
        : recSeq_(recSeq), timerSeq_(timerSeq) {}
};

} // namespace avgweb

class cPluginAvgWeb : public cPlugin {
public:
    ~cPluginAvgWeb() override
    {
        statusMonitor_.reset();
    }

    const char *Version(void) override { return "1.2.0"; }
    const char *Description(void) override { return "ReelBox AVG II Web-App SVDRP Bridge"; }
    const char *MainMenuEntry(void) override { return nullptr; }

    bool Start(void) override
    {
        statusMonitor_ = std::make_unique<avgweb::cAvgWebStatus>(recSeq_, timerSeq_);
        return true;
    }

    void Stop(void) override
    {
        AbortPendingForShutdown();
        statusMonitor_.reset();
    }

    void MainThreadHook(void) override
    {
        ObserveSigtermHandler();
        if (ShutdownHandler.DoExit()) {
            AbortPendingForShutdown();
            return;
        }
        std::deque<std::shared_ptr<avgweb::MainJob>> batch;
        {
            std::lock_guard<std::mutex> lk(queueMu_);
            if (queue_.empty())
                return;
            batch.swap(queue_);
        }
        for (auto &job : batch) {
            {
                std::lock_guard<std::mutex> jlk(job->mu);
                if (job->state != avgweb::JobState::Queued)
                    continue;
                job->state = avgweb::JobState::Running;
            }
            int rc = 554;
            std::string rep;
            job->fn(rc, rep);
            {
                std::lock_guard<std::mutex> jlk(job->mu);
                job->replyCode = rc;
                job->reply = std::move(rep);
                job->state = avgweb::JobState::Done;
                job->finishedAt = std::chrono::steady_clock::now();
                job->cv.notify_one();
            }
        }
    }

    const char **SVDRPHelpPages(void) override
    {
        static const char *help[] = {
            "LREC\n    List all recordings as pure in-memory JSON lines keyed by full fileName.",
            "RSEQ\n    Return monotonic recording/timer change sequence numbers without blocking.",
            "JOB <json>\n    Query status and final result of a main-thread job by jobId.",
            "DELR <json>\n    Delete recording by full fileName.",
            "MOVR <json>\n    Rename or move recording by full fileName.",
            "CUTR <json>\n    Cut recording by full fileName (overwrite requires matching full editedFileName).",
            "PLAYR <json>\n    Play recording on TV or resolve stream metadata by full fileName.",
            "MARKSR <json>\n    Save cut marks for recording by full fileName.",
            "RESUMER <json>\n    Save or reset resume position for recording by full fileName.",
            "LTIM\n    List all local timers as JSON lines with full check line and event.",
            "NEWT_EV <json>\n    Create timer for EPG event via VDR cTimer(cEvent) constructor.",
            "NEWT <json>\n    Create manual timer via VDR cTimer::Parse.",
            "MODT <json>\n    Modify or toggle timer only when id and check line match.",
            "DELT <json>\n    Delete timer only when id and check line match.",
            "EVTIMER <json>\n    Resolve event timer status (none|deletable|mehrdeutig).",
            "EVDESC <json>\n    Fetch event full description and timer status.",
            "EPG <json>\n    Fetch bounded EPG events per channel and time window.",
            nullptr
        };
        return help;
    }

    cString SVDRPCommand(const char *Command, const char *Option, int &ReplyCode) override
    {
        if (!Command)
            return nullptr;
        ObserveSigtermHandler();

        if (strcasecmp(Command, "LREC") == 0)
            return CmdLREC(ReplyCode);
        if (strcasecmp(Command, "RSEQ") == 0)
            return CmdRSEQ(ReplyCode);
        if (strcasecmp(Command, "JOB") == 0)
            return CmdJOB(Option, ReplyCode);
        if (strcasecmp(Command, "DELR") == 0)
            return CmdDELR(Option, ReplyCode);
        if (strcasecmp(Command, "MOVR") == 0)
            return CmdMOVR(Option, ReplyCode);
        if (strcasecmp(Command, "CUTR") == 0)
            return CmdCUTR(Option, ReplyCode);
        if (strcasecmp(Command, "PLAYR") == 0)
            return CmdPLAYR(Option, ReplyCode);
        if (strcasecmp(Command, "MARKSR") == 0)
            return CmdMARKSR(Option, ReplyCode);
        if (strcasecmp(Command, "RESUMER") == 0)
            return CmdRESUMER(Option, ReplyCode);
        if (strcasecmp(Command, "LTIM") == 0)
            return CmdLTIM(ReplyCode);
        if (strcasecmp(Command, "NEWT_EV") == 0)
            return CmdNEWT_EV(Option, ReplyCode);
        if (strcasecmp(Command, "NEWT") == 0)
            return CmdNEWT(Option, ReplyCode);
        if (strcasecmp(Command, "MODT") == 0)
            return CmdMODT(Option, ReplyCode);
        if (strcasecmp(Command, "DELT") == 0)
            return CmdDELT(Option, ReplyCode);
        if (strcasecmp(Command, "EVTIMER") == 0)
            return CmdEVTIMER(Option, ReplyCode, false);
        if (strcasecmp(Command, "EVDESC") == 0)
            return CmdEVTIMER(Option, ReplyCode, true);
        if (strcasecmp(Command, "EPG") == 0)
            return CmdEPG(Option, ReplyCode);

        return nullptr;
    }

private:
    std::mutex queueMu_;
    std::deque<std::shared_ptr<avgweb::MainJob>> queue_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> sawSigtermHandler_{false};

    std::mutex jobsMu_;
    std::map<uint64_t, std::shared_ptr<avgweb::MainJob>> trackedJobs_;
    std::atomic<uint64_t> nextJobId_{1};

    std::unique_ptr<avgweb::cAvgWebStatus> statusMonitor_;
    std::atomic<uint64_t> recSeq_{1};
    std::atomic<uint64_t> timerSeq_{1};
    std::atomic<int> recCount_{0};
    std::mutex rseqMu_;
    cStateKey recStateKey_;
    int recHandlerState_ = 0;

    void ObserveSigtermHandler()
    {
        if (!sawSigtermHandler_.load(std::memory_order_relaxed) && avgweb::HasCustomSigtermHandler())
            sawSigtermHandler_.store(true, std::memory_order_relaxed);
    }

    bool IsShuttingDownFromSignal() const
    {
        return sawSigtermHandler_.load(std::memory_order_relaxed) && !avgweb::HasCustomSigtermHandler();
    }

    void AbortPendingForShutdown()
    {
        std::deque<std::shared_ptr<avgweb::MainJob>> pending;
        {
            std::lock_guard<std::mutex> lk(queueMu_);
            stopping_.store(true, std::memory_order_release);
            pending.swap(queue_);
        }
        for (auto &job : pending) {
            std::lock_guard<std::mutex> jlk(job->mu);
            if (job->state == avgweb::JobState::Queued) {
                job->state = avgweb::JobState::Canceled;
                job->replyCode = 554;
                job->reply = avgweb::JsonError("stopping", "VDR wird beendet");
                job->finishedAt = std::chrono::steady_clock::now();
                job->cv.notify_one();
            }
        }
    }

    void TrackPendingJob(const std::shared_ptr<avgweb::MainJob> &job)
    {
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lk(jobsMu_);
        for (auto it = trackedJobs_.begin(); it != trackedJobs_.end(); ) {
            bool expired = false;
            {
                std::lock_guard<std::mutex> jlk(it->second->mu);
                if ((it->second->state == avgweb::JobState::Done || it->second->state == avgweb::JobState::Canceled) &&
                    (now - it->second->finishedAt) > avgweb::kTrackedJobTTL) {
                    expired = true;
                }
            }
            if (expired)
                it = trackedJobs_.erase(it);
            else
                ++it;
        }
        while (trackedJobs_.size() >= avgweb::kMaxTrackedJobs)
            trackedJobs_.erase(trackedJobs_.begin());
        trackedJobs_[job->id] = job;
    }

    cString RunOnMainThread(std::function<void(int &, std::string &)> fn, int &ReplyCode, bool trackIfRunning = true)
    {
        using namespace avgweb;
        if (cThread::IsMainThread()) {
            std::string rep;
            fn(ReplyCode, rep);
            return rep.c_str();
        }
        if (stopping_.load(std::memory_order_acquire) || IsShuttingDownFromSignal()) {
            stopping_.store(true, std::memory_order_release);
            ReplyCode = 554;
            return JsonError("stopping", "VDR wird beendet").c_str();
        }
        auto job = std::make_shared<MainJob>();
        job->id = nextJobId_.fetch_add(1, std::memory_order_relaxed);
        job->fn = std::move(fn);
        {
            std::lock_guard<std::mutex> lk(queueMu_);
            if (stopping_.load(std::memory_order_acquire)) {
                ReplyCode = 554;
                return JsonError("stopping", "VDR wird beendet").c_str();
            }
            queue_.push_back(job);
        }
        // Wake VDR's main loop immediately instead of waiting up to 1s in Interface->GetKey(1000).
        WakeMainThread();

        const auto deadline = std::chrono::steady_clock::now() + kMainThreadTimeout;
        std::unique_lock<std::mutex> jlk(job->mu);
        while (job->state != JobState::Done && job->state != JobState::Canceled) {
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                break;
            auto sliceEnd = std::min(deadline, now + kMainThreadPollSlice);
            job->cv.wait_until(jlk, sliceEnd, [&]() {
                return job->state == JobState::Done || job->state == JobState::Canceled;
            });
            if (job->state == JobState::Done || job->state == JobState::Canceled)
                break;
            if (stopping_.load(std::memory_order_acquire) || IsShuttingDownFromSignal()) {
                stopping_.store(true, std::memory_order_release);
                if (job->state == JobState::Queued) {
                    job->state = JobState::Canceled;
                    job->replyCode = 554;
                    job->reply = JsonError("stopping", "VDR wird beendet");
                    job->finishedAt = std::chrono::steady_clock::now();
                }
                break;
            }
            if (job->state == JobState::Queued) {
                jlk.unlock();
                WakeMainThread();
                jlk.lock();
            }
        }
        if (job->state == JobState::Done || job->state == JobState::Canceled) {
            ReplyCode = job->replyCode;
            return job->reply.c_str();
        }
        if (job->state == JobState::Running) {
            if (trackIfRunning) {
                jlk.unlock();
                TrackPendingJob(job);
                ReplyCode = 554;
                return JsonError("job_pending",
                                 "Aktion läuft noch in VDR – Ergebnis wird abgefragt",
                                 false, 0, "", "", job->id, true).c_str();
            }
            ReplyCode = 554;
            return JsonError("main_thread_timeout",
                             "VDR-Hauptthread hat innerhalb von 2 Sekunden nicht geantwortet").c_str();
        }
        // Job never started on the main thread -> cancel cleanly so it will never execute later.
        job->state = JobState::Canceled;
        job->finishedAt = std::chrono::steady_clock::now();
        ReplyCode = 554;
        return JsonError("main_thread_timeout",
                         "VDR-Hauptthread hat innerhalb von 2 Sekunden nicht geantwortet").c_str();
    }

    // Pure SVDRP-thread query: returns monotonic change counters without touching MainThreadHook or disk.
    cString CmdRSEQ(int &ReplyCode)
    {
        using namespace avgweb;
        std::lock_guard<std::mutex> lk(rseqMu_);
        if (const cRecordings *recs = cRecordings::GetRecordingsRead(recStateKey_)) {
            recCount_.store(recs->Count(), std::memory_order_relaxed);
            recStateKey_.Remove();
            recSeq_.fetch_add(1, std::memory_order_relaxed);
        }
        if (RecordingsHandler.StateChanged(recHandlerState_)) {
            recSeq_.fetch_add(1, std::memory_order_relaxed);
        }
        std::string out;
        JsonObjWriter w(out);
        w.UInt("recSeq", recSeq_.load(std::memory_order_relaxed));
        w.Int("recCount", recCount_.load(std::memory_order_relaxed));
        w.UInt("timerSeq", timerSeq_.load(std::memory_order_relaxed));
        w.Close();
        ReplyCode = 900;
        return out.c_str();
    }

    // Pure SVDRP-thread query: reports status and real outcome of a MainThreadHook job that outlived 2s.
    cString CmdJOB(const char *Option, int &ReplyCode)
    {
        using namespace avgweb;
        JsonVal req;
        if (!JsonParser::Parse(Option, req) || req.type != JsonVal::kObj) {
            ReplyCode = 501;
            return JsonError("invalid_json", "Ungültige Anfrage").c_str();
        }
        uint64_t jobId = static_cast<uint64_t>(req.Int("jobId", 0));
        if (jobId == 0) {
            ReplyCode = 501;
            return JsonError("invalid_args", "Auftrags-ID erforderlich").c_str();
        }
        std::shared_ptr<MainJob> job;
        {
            std::lock_guard<std::mutex> lk(jobsMu_);
            auto it = trackedJobs_.find(jobId);
            if (it != trackedJobs_.end())
                job = it->second;
        }
        if (!job) {
            ReplyCode = 550;
            return JsonError("job_not_found", "Auftrag nicht gefunden").c_str();
        }
        JobState st;
        int rc = 554;
        std::string rep;
        {
            std::lock_guard<std::mutex> jlk(job->mu);
            st = job->state;
            rc = job->replyCode;
            rep = job->reply;
        }
        std::string out;
        JsonObjWriter w(out);
        w.Bool("ok", true);
        w.UInt("jobId", jobId);
        if (st == JobState::Running || st == JobState::Queued) {
            w.Str("status", "running");
        } else {
            w.Str("status", st == JobState::Done ? "done" : "canceled");
            w.Int("replyCode", rc);
            if (!rep.empty() && rep.front() == '{')
                w.Raw("reply", rep);
            else
                w.Str("reply", rep);
        }
        w.Close();
        ReplyCode = 900;
        return out.c_str();
    }

    // Pure in-memory MainThreadHook snapshot of recordings (strictly NO disk/NAS file access:
    // resume, marks, index length, and size are read by avgphone with bounded storage-separated timeouts).
    cString CmdLREC(int &ReplyCode)
    {
        using namespace avgweb;
        auto snaps = std::make_shared<std::vector<RecSnapshot>>();
        int snapRc = 554;
        cString snapRes = RunOnMainThread([snaps](int &rc, std::string &rep) {
            LOCK_RECORDINGS_READ;
            snaps->reserve(static_cast<size_t>(Recordings->Count()));
            for (const cRecording *rec = Recordings->First(); rec; rec = Recordings->Next(rec)) {
                RecSnapshot s;
                s.fileName = rec->FileName() ? rec->FileName() : "";
                s.id = rec->Id();
                s.rawTitle = rec->Name() ? rec->Name() : "";
                cString base = rec->BaseName();
                cString folder = rec->Folder();
                s.title = *base ? *base : s.rawTitle;
                s.folder = *folder ? *folder : "";
                if (const cRecordingInfo *info = rec->Info()) {
                    cString cid = info->ChannelID().ToString();
                    if (*cid && std::strcmp(*cid, "0-0-0-0") != 0)
                        s.channelId = *cid;
                    if (info->ChannelName())
                        s.channelName = info->ChannelName();
                    if (info->ShortText())
                        s.subtitle = info->ShortText();
                    if (info->Description())
                        s.description = info->Description();
                    s.hasVideo = RecordingHasVideo(info);
                }
                s.start = rec->Start();
                double fps = rec->FramesPerSecond();
                s.fps = fps > 0.0 ? fps : DEFAULTFRAMESPERSECOND;
                s.isPes = rec->IsPesRecording();
                s.isEdited = rec->IsEdited();
                s.inUse = rec->IsInUse();
                snaps->push_back(std::move(s));
            }
            rc = 900;
            rep = "ok";
        }, snapRc, false);

        if (snapRc != 900) {
            ReplyCode = snapRc;
            return snapRes;
        }
        recCount_.store(static_cast<int>(snaps->size()), std::memory_order_relaxed);
        if (snaps->empty()) {
            ReplyCode = 901;
            return "{\"empty\":true}";
        }

        std::string out;
        for (const auto &s : *snaps) {
            std::string line;
            JsonObjWriter w(line);
            w.Str("fileName", s.fileName);
            w.Int("id", s.id);
            w.Str("rawTitle", s.rawTitle);
            w.Str("title", s.title);
            w.Str("folder", s.folder);
            w.Str("channelId", s.channelId);
            w.Str("channelName", s.channelName);
            if (!s.subtitle.empty())
                w.Str("subtitle", s.subtitle);
            if (!s.description.empty())
                w.Str("description", s.description);
            w.Int("start", static_cast<int64_t>(s.start));
            w.Double("fps", s.fps);
            w.Bool("isPes", s.isPes);
            w.Bool("isEdited", s.isEdited);
            w.Bool("hasVideo", s.hasVideo);
            w.Int("inUse", s.inUse);
            if (s.inUse != 0)
                w.Str("inUseReason", InUseReason(s.inUse));
            w.Close();
            if (!out.empty())
                out.push_back('\n');
            out.append(line);
        }
        ReplyCode = 900;
        return out.c_str();
    }

    cString CmdDELR(const char *Option, int &ReplyCode)
    {
        using namespace avgweb;
        JsonVal req;
        if (!JsonParser::Parse(Option, req) || req.type != JsonVal::kObj) {
            ReplyCode = 501;
            return JsonError("invalid_json", "Ungültige Anfrage").c_str();
        }
        std::string fileName = req.Str("fileName");
        if (fileName.empty()) {
            ReplyCode = 501;
            return JsonError("missing_filename", "Vollständiger Dateiname erforderlich").c_str();
        }

        return RunOnMainThread([this, fileName = std::move(fileName)](int &rc, std::string &rep) {
            LOCK_RECORDINGS_WRITE;
            Recordings->SetExplicitModify();
            cRecording *rec = Recordings->GetByName(fileName.c_str());
            if (!rec) {
                rc = 550;
                rep = JsonError("not_found", "Aufnahme nicht gefunden – bitte Ansicht aktualisieren");
                return;
            }
            if (int inUse = rec->IsInUse()) {
                std::string reason = InUseReason(inUse);
                rc = 550;
                rep = JsonError("in_use", "Aufnahme ist in Benutzung: " + reason, false, inUse, reason);
                return;
            }
            if (!rec->Delete()) {
                rc = 554;
                rep = JsonError("delete_failed", "Aufnahme konnte nicht gelöscht werden");
                return;
            }
            {
                LOCK_DELETEDRECORDINGS_WRITE;
                Recordings->Del(rec, false);
                DeletedRecordings->Add(rec);
            }
            Recordings->SetModified();
            Recordings->TouchUpdate();
            recSeq_.fetch_add(1, std::memory_order_relaxed);

            std::string out;
            JsonObjWriter w(out);
            w.Bool("ok", true);
            w.Str("fileName", fileName);
            w.Close();
            rc = 900;
            rep = std::move(out);
        }, ReplyCode);
    }

    cString CmdMOVR(const char *Option, int &ReplyCode)
    {
        using namespace avgweb;
        JsonVal req;
        if (!JsonParser::Parse(Option, req) || req.type != JsonVal::kObj) {
            ReplyCode = 501;
            return JsonError("invalid_json", "Ungültige Anfrage").c_str();
        }
        std::string fileName = req.Str("fileName");
        std::string newName = req.Str("newName");
        if (fileName.empty() || !IsValidNewRecName(newName)) {
            ReplyCode = 501;
            return JsonError("invalid_args", "Dateiname und gültiger neuer Name erforderlich").c_str();
        }

        return RunOnMainThread([this, fileName = std::move(fileName), newName = std::move(newName)](int &rc, std::string &rep) {
            LOCK_RECORDINGS_WRITE;
            Recordings->SetExplicitModify();
            cRecording *rec = Recordings->GetByName(fileName.c_str());
            if (!rec) {
                rc = 550;
                rep = JsonError("not_found", "Aufnahme nicht gefunden – bitte Ansicht aktualisieren");
                return;
            }
            if (int inUse = rec->IsInUse()) {
                std::string reason = InUseReason(inUse);
                rc = 550;
                rep = JsonError("in_use", "Aufnahme ist in Benutzung: " + reason, false, inUse, reason);
                return;
            }
            if (!rec->ChangeName(newName.c_str())) {
                rc = 554;
                rep = JsonError("move_failed", "Aufnahme konnte nicht umbenannt oder verschoben werden");
                return;
            }
            Recordings->SetModified();
            Recordings->TouchUpdate();
            recSeq_.fetch_add(1, std::memory_order_relaxed);

            std::string out;
            JsonObjWriter w(out);
            w.Bool("ok", true);
            w.Str("fileName", rec->FileName() ? rec->FileName() : "");
            w.Str("name", rec->Name() ? rec->Name() : "");
            w.Close();
            rc = 900;
            rep = std::move(out);
        }, ReplyCode);
    }

    cString CmdCUTR(const char *Option, int &ReplyCode)
    {
        using namespace avgweb;
        JsonVal req;
        if (!JsonParser::Parse(Option, req) || req.type != JsonVal::kObj) {
            ReplyCode = 501;
            return JsonError("invalid_json", "Ungültige Anfrage").c_str();
        }
        std::string fileName = req.Str("fileName");
        bool overwrite = req.Bool("overwrite", false);
        std::string expectedEdited = req.Str("editedFileName");
        if (fileName.empty()) {
            ReplyCode = 501;
            return JsonError("missing_filename", "Vollständiger Dateiname erforderlich").c_str();
        }

        return RunOnMainThread([this, fileName = std::move(fileName), overwrite,
                                expectedEdited = std::move(expectedEdited)](int &rc, std::string &rep) {
            LOCK_RECORDINGS_READ;
            const cRecording *rec = Recordings->GetByName(fileName.c_str());
            if (!rec) {
                rc = 550;
                rep = JsonError("not_found", "Aufnahme nicht gefunden – bitte Ansicht aktualisieren");
                return;
            }
            if (int inUse = rec->IsInUse()) {
                std::string reason = InUseReason(inUse);
                rc = 550;
                rep = JsonError("in_use", "Aufnahme ist in Benutzung: " + reason, false, inUse, reason);
                return;
            }
            cMarks marks;
            if (!marks.Load(rec->FileName(), rec->FramesPerSecond(), rec->IsPesRecording()) || marks.Count() == 0) {
                rc = 554;
                rep = JsonError("no_marks", "Keine Schnittmarken vorhanden");
                return;
            }
            cString edited = cCutter::EditedFileName(rec->FileName());
            if (!*edited || std::strcmp(*edited, rec->FileName()) == 0) {
                rc = 554;
                rep = JsonError("cut_invalid", "Schnittziel konnte nicht bestimmt werden");
                return;
            }
            std::string editedStr(*edited);
            bool exists = (access(editedStr.c_str(), F_OK) == 0) || (Recordings->GetByName(editedStr.c_str()) != nullptr);

            // Overwrite confirmation MUST bind to the exact full cut target computed now.
            if (!expectedEdited.empty() && expectedEdited != editedStr) {
                rc = 550;
                rep = JsonError("edited_target_changed",
                                "Das Schnittziel hat sich inzwischen geändert (" + editedStr + ") – bitte erneut bestätigen.",
                                true, 0, "", editedStr);
                return;
            }
            if (exists && (!overwrite || expectedEdited.empty() || expectedEdited != editedStr)) {
                rc = 550;
                rep = JsonError("edited_exists",
                                "Geschnittene Fassung existiert bereits (" + editedStr + ") – überschreiben?",
                                true, 0, "", editedStr);
                return;
            }
            if (!EnoughFreeDiskSpaceForEdit(rec->FileName())) {
                rc = 554;
                rep = JsonError("no_space", "Nicht genügend freier Speicherplatz für den Schnitt");
                return;
            }
            if (!RecordingsHandler.Add(ruCut, rec->FileName(), editedStr.c_str())) {
                rc = 554;
                rep = JsonError("cut_failed", "Schnittvorgang konnte nicht gestartet werden");
                return;
            }
            recSeq_.fetch_add(1, std::memory_order_relaxed);

            std::string out;
            JsonObjWriter w(out);
            w.Bool("ok", true);
            w.Str("fileName", rec->FileName());
            w.Str("editedFileName", editedStr);
            w.Close();
            rc = 900;
            rep = std::move(out);
        }, ReplyCode);
    }

    cString CmdPLAYR(const char *Option, int &ReplyCode)
    {
        using namespace avgweb;
        JsonVal req;
        if (!JsonParser::Parse(Option, req) || req.type != JsonVal::kObj) {
            ReplyCode = 501;
            return JsonError("invalid_json", "Ungültige Anfrage").c_str();
        }
        std::string fileName = req.Str("fileName");
        std::string target = req.Str("target", "tv");
        int64_t startSec = req.Int("startSec", -1);
        if (fileName.empty()) {
            ReplyCode = 501;
            return JsonError("missing_filename", "Vollständiger Dateiname erforderlich").c_str();
        }

        // Pure in-memory check on main thread (NO disk/NAS access for stream target!).
        if (target == "stream") {
            return RunOnMainThread([fileName = std::move(fileName)](int &rc, std::string &rep) {
                LOCK_RECORDINGS_READ;
                const cRecording *rec = Recordings->GetByName(fileName.c_str());
                if (!rec) {
                    rc = 550;
                    rep = JsonError("not_found", "Aufnahme nicht gefunden – bitte Ansicht aktualisieren");
                    return;
                }
                int inUse = rec->IsInUse();
                if (inUse & (ruCut | ruMove | ruCopy)) {
                    std::string reason = InUseReason(inUse);
                    rc = 550;
                    rep = JsonError("in_use", "Aufnahme ist in Benutzung: " + reason, false, inUse, reason);
                    return;
                }
                cString base = rec->BaseName();
                std::string title = *base ? *base : (rec->Name() ? rec->Name() : "");
                std::string out;
                JsonObjWriter w(out);
                w.Bool("ok", true);
                w.Str("fileName", rec->FileName());
                w.Str("title", title);
                w.Int("id", rec->Id());
                w.Bool("hasVideo", RecordingHasVideo(rec->Info()));
                w.Int("inUse", inUse);
                w.Close();
                rc = 900;
                rep = std::move(out);
            }, ReplyCode, false);
        }

        // For target == "tv": if startSec >= 0, write resume file on SVDRP thread (never block main thread on NAS!).
        if (startSec >= 0) {
            std::string prePath;
            double preFps = DEFAULTFRAMESPERSECOND;
            bool preIsPes = false;
            {
                LOCK_RECORDINGS_READ;
                const cRecording *rec = Recordings->GetByName(fileName.c_str());
                if (!rec) {
                    ReplyCode = 550;
                    return JsonError("not_found", "Aufnahme nicht gefunden – bitte Ansicht aktualisieren").c_str();
                }
                prePath = rec->FileName();
                preFps = rec->FramesPerSecond() > 0.0 ? rec->FramesPerSecond() : DEFAULTFRAMESPERSECOND;
                preIsPes = rec->IsPesRecording();
            }
            cResumeFile resume(prePath.c_str(), preIsPes);
            int frame = static_cast<int>(std::llround(static_cast<double>(startSec) * preFps));
            if (frame <= 0)
                resume.Delete();
            else
                resume.Save(frame);
        }

        return RunOnMainThread([this, fileName = std::move(fileName)](int &rc, std::string &rep) {
            std::string resolvedPath;
            std::string title;
            int recId = 0;

            {
                LOCK_RECORDINGS_READ;
                const cRecording *rec = Recordings->GetByName(fileName.c_str());
                if (!rec) {
                    rc = 550;
                    rep = JsonError("not_found", "Aufnahme nicht gefunden – bitte Ansicht aktualisieren");
                    return;
                }
                int inUse = rec->IsInUse();
                if (inUse & (ruCut | ruMove | ruCopy)) {
                    std::string reason = InUseReason(inUse);
                    rc = 550;
                    rep = JsonError("in_use", "Aufnahme ist in Benutzung: " + reason, false, inUse, reason);
                    return;
                }
                resolvedPath = rec->FileName();
                cString base = rec->BaseName();
                title = *base ? *base : (rec->Name() ? rec->Name() : "");
                recId = rec->Id();
            }

            // Play on TV via VDR cReplayControl on main thread with NO locks held.
            cReplayControl::SetRecording(nullptr);
            cControl::Shutdown();
            cReplayControl::SetRecording(resolvedPath.c_str());
            cControl::Launch(new cReplayControl);
            cControl::Attach();
            recSeq_.fetch_add(1, std::memory_order_relaxed);

            std::string out;
            JsonObjWriter w(out);
            w.Bool("ok", true);
            w.Str("fileName", resolvedPath);
            w.Str("title", title);
            w.Int("id", recId);
            w.Close();
            rc = 900;
            rep = std::move(out);
        }, ReplyCode);
    }

    cString CmdMARKSR(const char *Option, int &ReplyCode)
    {
        using namespace avgweb;
        JsonVal req;
        if (!JsonParser::Parse(Option, req) || req.type != JsonVal::kObj) {
            ReplyCode = 501;
            return JsonError("invalid_json", "Ungültige Anfrage").c_str();
        }
        std::string fileName = req.Str("fileName");
        const JsonVal *marksArr = req.Get("marks");
        if (fileName.empty() || !marksArr || marksArr->type != JsonVal::kArr) {
            ReplyCode = 501;
            return JsonError("invalid_args", "Dateiname und Markenliste erforderlich").c_str();
        }
        std::vector<MarkSpec> parsedMarks;
        parsedMarks.reserve(marksArr->arr.size());
        for (const auto &mv : marksArr->arr) {
            if (mv.type != JsonVal::kObj)
                continue;
            double sec = mv.Num("seconds", -1.0);
            if (sec < 0.0)
                continue;
            std::string comment = mv.Str("comment");
            for (char &c : comment) {
                if (c == '\r' || c == '\n')
                    c = ' ';
            }
            parsedMarks.push_back(MarkSpec{sec, std::move(comment)});
        }
        bool clearAll = marksArr->arr.empty();

        return RunOnMainThread([this, fileName = std::move(fileName), parsedMarks = std::move(parsedMarks), clearAll](int &rc, std::string &rep) {
            LOCK_RECORDINGS_WRITE;
            Recordings->SetExplicitModify();
            cRecording *rec = Recordings->GetByName(fileName.c_str());
            if (!rec) {
                rc = 550;
                rep = JsonError("not_found", "Aufnahme nicht gefunden – bitte Ansicht aktualisieren");
                return;
            }
            if (int inUse = rec->IsInUse(); (inUse & (ruCut | ruMove | ruCopy)) != 0) {
                std::string reason = InUseReason(inUse);
                rc = 550;
                rep = JsonError("in_use", "Aufnahme ist in Benutzung: " + reason, false, inUse, reason);
                return;
            }

            double fps = rec->FramesPerSecond() > 0.0 ? rec->FramesPerSecond() : DEFAULTFRAMESPERSECOND;
            if (clearAll) {
                cMarks::DeleteMarksFile(rec);
                Recordings->SetModified();
                Recordings->TouchUpdate();
                recSeq_.fetch_add(1, std::memory_order_relaxed);
                std::string out;
                JsonObjWriter w(out);
                w.Bool("ok", true);
                w.Str("fileName", rec->FileName());
                w.Raw("marks", "[]");
                w.Close();
                rc = 900;
                rep = std::move(out);
                return;
            }

            cMarks marks;
            marks.Load(rec->FileName(), fps, rec->IsPesRecording());
            while (cMark *m = marks.First())
                marks.Del(m);
            for (const auto &ms : parsedMarks) {
                int pos = static_cast<int>(std::llround(ms.seconds * fps));
                if (pos < 0)
                    pos = 0;
                marks.Add(pos);
                if (cMark *m = marks.Get(pos))
                    m->SetComment(ms.comment.empty() ? nullptr : ms.comment.c_str());
            }
            marks.Sort();
            if (!marks.Save()) {
                rc = 554;
                rep = JsonError("marks_failed", "Schnittmarken konnten nicht gespeichert werden");
                return;
            }
            Recordings->SetModified();
            Recordings->TouchUpdate();
            recSeq_.fetch_add(1, std::memory_order_relaxed);

            std::string out;
            JsonObjWriter w(out);
            w.Bool("ok", true);
            w.Str("fileName", rec->FileName());
            w.Raw("marks", FormatMarksArray(marks, fps));
            w.Close();
            rc = 900;
            rep = std::move(out);
        }, ReplyCode);
    }

    cString CmdRESUMER(const char *Option, int &ReplyCode)
    {
        using namespace avgweb;
        JsonVal req;
        if (!JsonParser::Parse(Option, req) || req.type != JsonVal::kObj) {
            ReplyCode = 501;
            return JsonError("invalid_json", "Ungültige Anfrage").c_str();
        }
        std::string fileName = req.Str("fileName");
        double seconds = req.Num("seconds", -1.0);
        if (fileName.empty() || seconds < 0.0) {
            ReplyCode = 501;
            return JsonError("invalid_args", "Dateiname und Position erforderlich").c_str();
        }

        // Read pure in-memory metadata under LOCK_RECORDINGS_READ, then run file I/O
        // (cResumeFile::Delete/Save) outside the main thread and with NO VDR locks held!
        std::string resolvedPath;
        double fps = DEFAULTFRAMESPERSECOND;
        bool isPes = false;
        {
            LOCK_RECORDINGS_READ;
            const cRecording *rec = Recordings->GetByName(fileName.c_str());
            if (!rec) {
                ReplyCode = 550;
                return JsonError("not_found", "Aufnahme nicht gefunden – bitte Ansicht aktualisieren").c_str();
            }
            resolvedPath = rec->FileName();
            fps = rec->FramesPerSecond() > 0.0 ? rec->FramesPerSecond() : DEFAULTFRAMESPERSECOND;
            isPes = rec->IsPesRecording();
        }

        int frame = static_cast<int>(std::llround(seconds * fps));
        cResumeFile resume(resolvedPath.c_str(), isPes);
        if (frame <= 0) {
            frame = 0;
            resume.Delete();
        } else if (!resume.Save(frame)) {
            ReplyCode = 554;
            return JsonError("resume_failed", "Fortsetzungsposition konnte nicht gespeichert werden").c_str();
        }

        {
            LOCK_RECORDINGS_WRITE;
            Recordings->SetExplicitModify();
            Recordings->ResetResume(resolvedPath.c_str());
            Recordings->SetModified();
            Recordings->TouchUpdate();
        }
        recSeq_.fetch_add(1, std::memory_order_relaxed);

        std::string out;
        JsonObjWriter w(out);
        w.Bool("ok", true);
        w.Str("fileName", resolvedPath);
        w.Int("resumeFrame", frame);
        w.Double("resumeSeconds", frame > 0 ? std::round((static_cast<double>(frame) / fps) * 100.0) / 100.0 : 0.0);
        w.Close();
        ReplyCode = 900;
        return out.c_str();
    }

    // Pure read-and-copy in SVDRP thread.
    cString CmdLTIM(int &ReplyCode)
    {
        using namespace avgweb;
        LOCK_TIMERS_READ;
        LOCK_CHANNELS_READ;
        LOCK_SCHEDULES_READ;

        std::string out;
        for (const cTimer *t = Timers->First(); t; t = Timers->Next(t)) {
            if (t->Remote())
                continue;
            std::string line = FormatTimerJson(t, Schedules);
            if (!out.empty())
                out.push_back('\n');
            out.append(line);
        }
        if (out.empty()) {
            ReplyCode = 901;
            return "{\"empty\":true}";
        }
        ReplyCode = 900;
        return out.c_str();
    }

    cString CmdNEWT_EV(const char *Option, int &ReplyCode)
    {
        using namespace avgweb;
        JsonVal req;
        if (!JsonParser::Parse(Option, req) || req.type != JsonVal::kObj) {
            ReplyCode = 501;
            return JsonError("invalid_json", "Ungültige Anfrage").c_str();
        }
        std::string chStr = req.Str("channelId");
        tChannelID chId = tChannelID::FromString(chStr.c_str());
        tEventID evId = static_cast<tEventID>(req.Int("eventId", 0));
        time_t start = static_cast<time_t>(req.Int("start", 0));
        std::string folder = req.Str("folder");
        if (!chId.Valid() || (evId == 0 && start <= 0)) {
            ReplyCode = 501;
            return JsonError("invalid_args", "Kanal-ID und Event-ID oder Beginn erforderlich").c_str();
        }

        return RunOnMainThread([chId, evId, start, folder = std::move(folder)](int &rc, std::string &rep) {
            // Identical to VDR menu.c:1804-1812: Timers -> Channels -> Schedules so
            // cTimer(const cEvent *)'s internal LOCK_CHANNELS_READ (timers.c:201) satisfies DEBUG_LOCKSEQ.
            LOCK_TIMERS_WRITE;
            LOCK_CHANNELS_READ;
            LOCK_SCHEDULES_READ;

            const cEvent *ev = ResolveScheduleEvent(Schedules, chId, evId, start);
            if (!ev) {
                rc = 550;
                rep = JsonError("event_not_found", "Sendung im EPG nicht gefunden");
                return;
            }

            std::string fileBuf;
            const char *fileArg = nullptr;
            if (!folder.empty()) {
                const char *evTitle = (ev->Title() && *ev->Title()) ? ev->Title() : "Aufnahme";
                fileBuf = folder + "~" + evTitle;
                fileArg = fileBuf.c_str();
            }

            cTimer *timer = new cTimer(ev, fileArg);
            if (!timer->Channel()) {
                delete timer;
                rc = 550;
                rep = JsonError("channel_not_found", "Sender nicht gefunden");
                return;
            }
            if (const cTimer *existing = Timers->GetTimer(timer)) {
                std::string exCheck = TimerCheckLine(existing);
                delete timer;
                rc = 550;
                rep = JsonError("exists", "Timer existiert bereits: " + exCheck);
                return;
            }
            timer->ClrFlags(tfRecording);
            Timers->SetExplicitModify();
            Timers->Add(timer);
            Timers->SetModified();

            rc = 900;
            rep = FormatTimerJson(timer, Schedules);
        }, ReplyCode);
    }

    cString CmdNEWT(const char *Option, int &ReplyCode)
    {
        using namespace avgweb;
        JsonVal req;
        if (!JsonParser::Parse(Option, req) || req.type != JsonVal::kObj) {
            ReplyCode = 501;
            return JsonError("invalid_json", "Ungültige Anfrage").c_str();
        }
        std::string spec = req.Str("spec");
        if (spec.empty()) {
            ReplyCode = 501;
            return JsonError("missing_spec", "Timerzeile erforderlich").c_str();
        }

        return RunOnMainThread([spec = std::move(spec)](int &rc, std::string &rep) {
            // Parse BEFORE locking Timers/Channels because cTimer::Parse acquires LOCK_CHANNELS_READ (timers.c:489).
            cTimer *timer = new cTimer;
            if (!timer->Parse(spec.c_str())) {
                delete timer;
                rc = 501;
                rep = JsonError("invalid_timer", "Ungültige Timer-Einstellungen");
                return;
            }

            LOCK_TIMERS_WRITE;
            if (const cTimer *existing = Timers->GetTimer(timer)) {
                if (!existing->IsPatternTimer() && !timer->IsPatternTimer()) {
                    delete timer;
                    rc = 550;
                    rep = JsonError("exists", "Timer existiert bereits");
                    return;
                }
            }
            timer->ClrFlags(tfRecording);
            Timers->SetExplicitModify();
            Timers->Add(timer);
            if (timer->IsPatternTimer())
                timer->TriggerRespawn(); // Only LOCK_TIMERS_WRITE held!
            Timers->SetModified();

            LOCK_CHANNELS_READ;
            LOCK_SCHEDULES_READ;
            if (!timer->IsPatternTimer())
                timer->SetEventFromSchedule(Schedules);
            rc = 900;
            rep = FormatTimerJson(timer, Schedules);
        }, ReplyCode);
    }

    cString CmdMODT(const char *Option, int &ReplyCode)
    {
        using namespace avgweb;
        JsonVal req;
        if (!JsonParser::Parse(Option, req) || req.type != JsonVal::kObj) {
            ReplyCode = 501;
            return JsonError("invalid_json", "Ungültige Anfrage").c_str();
        }
        int id = static_cast<int>(req.Int("id", 0));
        std::string check = req.Str("check");
        std::string toggle = req.Str("toggle");
        std::string spec = req.Str("spec");
        bool forceRec = req.Bool("forceRecording", false);
        if (id <= 0 || check.empty() || (toggle.empty() && spec.empty())) {
            ReplyCode = 501;
            return JsonError("invalid_args", "Timer-ID, Prüfwert und Änderung erforderlich").c_str();
        }
        bool wantOff = !toggle.empty() && strcasecmp(toggle.c_str(), "off") == 0;
        bool wantOn = !toggle.empty() && strcasecmp(toggle.c_str(), "on") == 0;
        if (!toggle.empty() && !wantOn && !wantOff) {
            ReplyCode = 501;
            return JsonError("invalid_toggle", "toggle muss on oder off sein").c_str();
        }

        return RunOnMainThread([id, check = std::move(check), spec = std::move(spec),
                                wantOn, wantOff, forceRec](int &rc, std::string &rep) {
            // Hold ONLY LOCK_TIMERS_WRITE during Parse(), cRecordControls::Stop(), and TriggerRespawn().
            LOCK_TIMERS_WRITE;
            Timers->SetExplicitModify();
            cTimer *t = Timers->GetById(id);
            if (!t || t->Remote()) {
                rc = 550;
                rep = JsonError("not_found", "Timer existiert in VDR nicht mehr – bitte Ansicht aktualisieren");
                return;
            }
            std::string curCheck;
            {
                LOCK_CHANNELS_READ;
                curCheck = TimerCheckLine(t);
            }
            if (curCheck != check) {
                rc = 550;
                rep = JsonError("mismatch", "Timer stimmt nicht mehr mit VDR überein – bitte Ansicht aktualisieren");
                return;
            }

            bool isRec = t->Recording();
            if (isRec && !forceRec && (wantOff || !spec.empty())) {
                rc = 550;
                rep = JsonError("timer_recording",
                                std::string("Für „") + (t->File() ? t->File() : "") + "“ läuft gerade eine Aufnahme – wirklich ändern/stoppen?",
                                true);
                return;
            }

            cTimer next = *t;
            if (wantOn) {
                next.SetFlags(tfActive);
            } else if (wantOff) {
                next.ClrFlags(tfActive);
            } else if (!next.Parse(spec.c_str())) {
                rc = 501;
                rep = JsonError("invalid_timer", "Ungültige Timer-Einstellungen");
                return;
            }
            if (isRec && next.IsPatternTimer()) {
                rc = 550;
                rep = JsonError("timer_recording", "Laufender Timer kann nicht in einen Suchmuster-Timer geändert werden");
                return;
            }

            if (isRec && wantOff && forceRec)
                cRecordControls::Stop(t);

            *t = next;
            if (isRec && !(wantOff && forceRec))
                t->SetFlags(tfRecording);
            else
                t->ClrFlags(tfRecording);

            if (t->IsPatternTimer())
                t->SetEvent(nullptr);

            // TriggerRespawn() acquires LOCK_CHANNELS_READ + LOCK_SCHEDULES_WRITE internally (timers.c:971,974).
            // Neither Channels nor Schedules is held here (matches menu.c:1228 and svdrp.c:2144).
            t->TriggerRespawn();
            Timers->SetModified();

            LOCK_CHANNELS_READ;
            LOCK_SCHEDULES_READ;
            if (!t->IsPatternTimer())
                t->SetEventFromSchedule(Schedules);
            rc = 900;
            rep = FormatTimerJson(t, Schedules);
        }, ReplyCode);
    }

    cString CmdDELT(const char *Option, int &ReplyCode)
    {
        using namespace avgweb;
        JsonVal req;
        if (!JsonParser::Parse(Option, req) || req.type != JsonVal::kObj) {
            ReplyCode = 501;
            return JsonError("invalid_json", "Ungültige Anfrage").c_str();
        }
        int id = static_cast<int>(req.Int("id", 0));
        std::string check = req.Str("check");
        bool forceRec = req.Bool("forceRecording", false);
        if (id <= 0 || check.empty()) {
            ReplyCode = 501;
            return JsonError("invalid_args", "Timer-ID und Prüfwert erforderlich").c_str();
        }

        return RunOnMainThread([id, check = std::move(check), forceRec](int &rc, std::string &rep) {
            LOCK_TIMERS_WRITE;
            Timers->SetExplicitModify();
            cTimer *t = Timers->GetById(id);
            if (!t || t->Remote()) {
                rc = 550;
                rep = JsonError("not_found", "Timer existiert in VDR nicht mehr – bitte Ansicht aktualisieren");
                return;
            }
            std::string curCheck;
            {
                LOCK_CHANNELS_READ;
                curCheck = TimerCheckLine(t);
            }
            if (curCheck != check) {
                rc = 550;
                rep = JsonError("mismatch", "Timer stimmt nicht mehr mit VDR überein – bitte Ansicht aktualisieren");
                return;
            }
            if (t->Recording() && !forceRec) {
                rc = 550;
                rep = JsonError("timer_recording",
                                std::string("Für „") + (t->File() ? t->File() : "") + "“ läuft gerade eine Aufnahme – wirklich abbrechen und löschen?",
                                true);
                return;
            }
            if (t->Recording())
                cRecordControls::Stop(t);
            t->TriggerRespawn();
            Timers->Del(t);
            Timers->SetModified();

            std::string out;
            JsonObjWriter w(out);
            w.Bool("ok", true);
            w.Int("id", id);
            w.Close();
            rc = 900;
            rep = std::move(out);
        }, ReplyCode);
    }

    // Pure read-and-copy in SVDRP thread.
    cString CmdEVTIMER(const char *Option, int &ReplyCode, bool includeDesc)
    {
        using namespace avgweb;
        JsonVal req;
        if (!JsonParser::Parse(Option, req) || req.type != JsonVal::kObj) {
            ReplyCode = 501;
            return JsonError("invalid_json", "Ungültige Anfrage").c_str();
        }
        std::string chStr = req.Str("channelId");
        tChannelID chId = tChannelID::FromString(chStr.c_str());
        tEventID evId = static_cast<tEventID>(req.Int("eventId", 0));
        time_t start = static_cast<time_t>(req.Int("start", 0));
        if (!chId.Valid() || (evId == 0 && start <= 0)) {
            ReplyCode = 501;
            return JsonError("invalid_args", "Kanal-ID und Event-ID oder Beginn erforderlich").c_str();
        }

        LOCK_TIMERS_READ;
        LOCK_CHANNELS_READ;
        LOCK_SCHEDULES_READ;

        const cChannel *ch = Channels->GetByChannelID(chId);
        const cEvent *ev = ResolveScheduleEvent(Schedules, chId, evId, start);
        if (!ev) {
            ReplyCode = 550;
            return JsonError("event_not_found", "Sendung im EPG nicht gefunden").c_str();
        }
        EventTimerInfo info = FindEventTimer(Timers, Channels, ev);
        if (!includeDesc) {
            std::string out = FormatTimerInfoJson(info);
            ReplyCode = 900;
            return out.c_str();
        }
        cString cid = ch ? ch->GetChannelID().ToString() : chId.ToString();
        std::string out = FormatEventJson(ev, *cid, ch ? ch->Name() : nullptr, true, &info);
        ReplyCode = 900;
        return out.c_str();
    }

    // Pure read-and-copy in SVDRP thread.
    cString CmdEPG(const char *Option, int &ReplyCode)
    {
        using namespace avgweb;
        JsonVal req;
        if (!JsonParser::Parse(Option, req) || req.type != JsonVal::kObj) {
            ReplyCode = 501;
            return JsonError("invalid_json", "Ungültige Anfrage").c_str();
        }
        std::string chStr = req.Str("channelId");
        tChannelID chId = tChannelID::FromString(chStr.c_str());
        if (!chId.Valid()) {
            ReplyCode = 501;
            return JsonError("invalid_channel", "Ungültige Kanal-ID").c_str();
        }
        std::string mode = req.Str("mode", "window");
        std::string query = req.Str("q");
        int64_t from = req.Int("from", 0);
        int64_t to = req.Int("to", 0);
        int limit = static_cast<int>(req.Int("limit", kDefaultEpgLimit));
        if (limit <= 0)
            limit = kDefaultEpgLimit;
        if (limit > kMaxEpgLimit)
            limit = kMaxEpgLimit;
        bool withDesc = req.Bool("withDesc", false);
        bool withTimers = req.Bool("withTimers", true);

        // Strict VDR lock order: Timers -> Channels -> Schedules.
        cStateKey timersKey;
        const cTimers *timers = withTimers ? cTimers::GetTimersRead(timersKey) : nullptr;
        cStateKey channelsKey;
        const cChannels *channels = cChannels::GetChannelsRead(channelsKey);
        cStateKey schedulesKey;
        const cSchedules *schedules = cSchedules::GetSchedulesRead(schedulesKey);

        auto releaseLocks = [&]() {
            if (schedules) schedulesKey.Remove();
            if (channels) channelsKey.Remove();
            if (timers) timersKey.Remove();
        };

        if (!channels || !schedules) {
            releaseLocks();
            ReplyCode = 554;
            return JsonError("lock_failed", "EPG nicht verfügbar").c_str();
        }

        const cChannel *ch = channels->GetByChannelID(chId);
        // Pure read-only lookup by tChannelID (never mutates cChannel::schedule under read lock).
        const cSchedule *sched = schedules->GetSchedule(ch ? ch->GetChannelID() : chId);
        if (!sched || !sched->Events()) {
            releaseLocks();
            ReplyCode = 901;
            return "{\"empty\":true}";
        }

        cString cidStr = ch ? ch->GetChannelID().ToString() : chId.ToString();
        const char *chName = ch ? ch->Name() : "";
        time_t now = time(nullptr);
        bool chHasTimer = false;
        if (timers) {
            for (const cTimer *ti = timers->First(); ti; ti = timers->Next(ti)) {
                if (ti->Channel() && ti->Channel()->GetChannelID() == chId) {
                    chHasTimer = true;
                    break;
                }
            }
        }
        auto evalTimer = [&](const cEvent *ev, EventTimerInfo &ti) -> const EventTimerInfo * {
            if (!timers)
                return nullptr;
            if (!chHasTimer) {
                ti = EventTimerInfo{};
                ti.action = (ev->EndTime() <= now && !ev->IsRunning()) ? etaNone : etaRecord;
                return &ti;
            }
            ti = FindEventTimer(timers, channels, ev, now);
            return &ti;
        };

        std::string out;
        out.reserve(4096);

        if (mode == "nownext") {
            const cEvent *cur = sched->GetPresentEvent();
            const cEvent *nxt = sched->GetFollowingEvent();
            if (cur) {
                EventTimerInfo ti;
                out.append(FormatEventJson(cur, *cidStr, chName, withDesc, evalTimer(cur, ti), "now"));
            }
            if (nxt) {
                EventTimerInfo ti;
                if (!out.empty())
                    out.push_back('\n');
                out.append(FormatEventJson(nxt, *cidStr, chName, withDesc, evalTimer(nxt, ti), "next"));
            }
            releaseLocks();
            if (out.empty()) {
                ReplyCode = 901;
                return "{\"empty\":true}";
            }
            ReplyCode = 900;
            return out.c_str();
        }

        if (!query.empty()) {
            std::string needle = ToLowerAscii(query);
            int emitted = 0;
            for (const cEvent *ev = sched->Events()->First(); ev && emitted < limit; ev = sched->Events()->Next(ev)) {
                if (from > 0 && ev->EndTime() < from)
                    continue;
                if (ContainsCaseInsensitive(ev->Title(), needle) ||
                    ContainsCaseInsensitive(ev->ShortText(), needle) ||
                    ContainsCaseInsensitive(ev->Description(), needle)) {
                    EventTimerInfo ti;
                    if (!out.empty())
                        out.push_back('\n');
                    out.append(FormatEventJson(ev, *cidStr, chName, withDesc, evalTimer(ev, ti)));
                    emitted++;
                }
            }
            releaseLocks();
            if (out.empty()) {
                ReplyCode = 901;
                return "{\"empty\":true}";
            }
            ReplyCode = 900;
            return out.c_str();
        }

        // Bounded time-window query [from, to)
        int emitted = 0;
        bool truncated = false;
        time_t nextFrom = 0;
        for (const cEvent *ev = sched->Events()->First(); ev; ev = sched->Events()->Next(ev)) {
            if (from > 0 && ev->EndTime() <= from)
                continue;
            if (to > 0 && ev->StartTime() >= to)
                break;
            if (emitted >= limit) {
                truncated = true;
                nextFrom = ev->StartTime();
                break;
            }
            EventTimerInfo ti;
            if (!out.empty())
                out.push_back('\n');
            out.append(FormatEventJson(ev, *cidStr, chName, withDesc, evalTimer(ev, ti)));
            emitted++;
        }
        if (truncated) {
            std::string meta;
            JsonObjWriter mw(meta);
            mw.Bool("_meta", true);
            mw.Bool("truncated", true);
            mw.Int("nextFrom", static_cast<int64_t>(nextFrom));
            mw.Close();
            if (!out.empty())
                out.push_back('\n');
            out.append(meta);
        }

        releaseLocks();
        if (out.empty()) {
            ReplyCode = 901;
            return "{\"empty\":true}";
        }
        ReplyCode = 900;
        return out.c_str();
    }
};

VDRPLUGINCREATOR(cPluginAvgWeb);

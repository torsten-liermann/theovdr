/* SPDX-License-Identifier: GPL-2.0-only */
#include "display_menu.h"
#include "produkt_gen.h"
#include "theme.h"

#include <vdr/channels.h>
#include <vdr/device.h>
#include <vdr/epg.h>
#include <vdr/recording.h>
#include <vdr/timers.h>
#include <vdr/tools.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace skinavg {

namespace {

static std::string ExtractRecordingLeaf(const char *fullName, int level, bool isFolder)
{
    if (!fullName || !*fullName)
        return "";
    std::string s(fullName);
    if (level < 0) {
        std::string out;
        out.reserve(s.size() + 8);
        for (size_t i = 0; i < s.size(); i++) {
            if (s[i] == FOLDERDELIMCHAR) {
                out += " / ";
            } else if (s[i] == '%' && (i == 0 || s[i - 1] == FOLDERDELIMCHAR)) {
                /* strip VDR edited '%' prefix; we render a crisp CutMarks icon */
            } else {
                out.push_back(s[i]);
            }
        }
        return out;
    }

    size_t start = 0;
    for (int l = 0; l < level; l++) {
        size_t pos = s.find(FOLDERDELIMCHAR, start);
        if (pos == std::string::npos)
            break;
        start = pos + 1;
    }
    if (isFolder) {
        size_t end = s.find(FOLDERDELIMCHAR, start);
        return (end == std::string::npos) ? s.substr(start) : s.substr(start, end - start);
    }
    std::string leaf = s.substr(start);
    size_t slash = leaf.rfind(FOLDERDELIMCHAR);
    if (slash != std::string::npos)
        leaf = leaf.substr(slash + 1);
    if (!leaf.empty() && leaf[0] == '%')
        leaf.erase(0, 1);
    return leaf;
}

static std::string FormatTimerDay(const cTimer *Timer)
{
    if (!Timer) return "";
    if (Timer->WeekDays()) {
        static const char *wd[7] = {"Mo", "Di", "Mi", "Do", "Fr", "Sa", "So"};
        int bits = Timer->WeekDays();
        if (bits == 0x7F) return "Täglich";
        if (bits == 0x1F) return "Mo–Fr";
        if (bits == 0x60) return "Sa–So";
        std::string out;
        for (int i = 0; i < 7; i++) {
            if (bits & (1 << i)) {
                if (!out.empty()) out += ",";
                out += wd[i];
            }
        }
        return out;
    }
    return FormatShortDate(Timer->Day());
}

static const char *MenuCategoryName(eMenuCategory cat)
{
    switch (cat) {
        case mcMain:          return "Hauptmenue";
        case mcSchedule:      return "Programm";
        case mcScheduleNow:   return "Programm-Jetzt";
        case mcScheduleNext:  return "Programm-Danach";
        case mcChannel:       return "Kanaele";
        case mcChannelEdit:   return "Kanal-Bearb";
        case mcTimer:         return "Timer";
        case mcTimerEdit:     return "Timer-Bearb";
        case mcRecording:     return "Aufnahmen";
        case mcRecordingDel:  return "Aufnahmen-Geloescht";
        case mcRecordingInfo: return "Aufnahme-Info";
        case mcRecordingEdit: return "Aufnahme-Bearb";
        case mcEvent:         return "Sendung-Info";
        case mcText:          return "Text";
        case mcCommand:       return "Befehle";
        case mcSetup:         return "Einstellungen";
        case mcSetupOsd:      return "Setup-OSD";
        case mcSetupEpg:      return "Setup-EPG";
        case mcSetupDvb:      return "Setup-DVB";
        case mcSetupLnb:      return "Setup-LNB";
        case mcSetupCam:      return "Setup-CAM";
        case mcSetupRecord:   return "Setup-Aufnahme";
        case mcSetupReplay:   return "Setup-Wiedergabe";
        case mcSetupMisc:     return "Setup-Sonstiges";
        case mcSetupPlugins:  return "Setup-Plugins";
        case mcPluginSetup:   return "Plugin-Setup";
        default:              return "Menue";
    }
}

static std::string StripHotkeyPrefix(const std::string &s)
{
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || (s[i] >= '0' && s[i] <= '9')))
        i++;
    return s.substr(i);
}

static std::string CleanTimerFile(const char *file)
{
    if (!file || !*file) return "";
    std::string s(file);
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        if (c == FOLDERDELIMCHAR) out += " / ";
        else out.push_back(c);
    }
    return out;
}

} // namespace

cSkinAvgDisplayMenu::cSkinAvgDisplayMenu()
{
    Fonts().Ensure(OSD_H);
    surf_.Open(0, 0, OSD_W, OSD_H);
    rows_.resize(MAX_ROWS);
    UpdateEditableWidth();
}

bool cSkinAvgDisplayMenu::IsSetupOrEditMenu() const
{
    switch (MenuCategory()) {
        case mcSetup:
        case mcSetupOsd:
        case mcSetupEpg:
        case mcSetupDvb:
        case mcSetupLnb:
        case mcSetupCam:
        case mcSetupRecord:
        case mcSetupReplay:
        case mcSetupMisc:
        case mcSetupPlugins:
        case mcPluginSetup:
        case mcTimerEdit:
        case mcChannelEdit:
        case mcRecordingEdit:
            return true;
        default:
            return false;
    }
}

int cSkinAvgDisplayMenu::ComputeTabCol1(int availW)
{
    int t1 = Tab(1);
    if (t1 <= 0)
        t1 = availW * 55 / 100;
    else if (IsSetupOrEditMenu())
        t1 += 14;
    int minValW = IsSetupOrEditMenu() ? 175 : 150;
    int maxCol1 = std::max(140, availW - minValW);
    int minCol1 = IsSetupOrEditMenu() ? 150 : 60;
    return std::clamp(t1, minCol1, maxCol1);
}

void cSkinAvgDisplayMenu::UpdateEditableWidth()
{
    int rw = PanelWidth() - 2 * MARGIN_X - 10;
    int availW = std::max(120, rw - 24);
    int col1 = ComputeTabCol1(availW);
    SetEditableWidth(std::max(80, availW - col1));
}

void cSkinAvgDisplayMenu::SetMenuCategory(eMenuCategory MenuCategory)
{
    cSkinDisplayMenu::SetMenuCategory(MenuCategory);
    bool newSidebar = (MenuCategory == mcMain);
    if (newSidebar != sidebarMode_) {
        sidebarMode_ = newSidebar;
        dirtyFull_ = true;
    }
    UpdateEditableWidth();
}

void cSkinAvgDisplayMenu::SetMenuSortMode(eMenuSortMode MenuSortMode)
{
    if (sortMode_ != MenuSortMode) {
        sortMode_ = MenuSortMode;
        dirtyHeader_ = true;
    }
}

void cSkinAvgDisplayMenu::SetTabs(int Tab1, int Tab2, int Tab3, int Tab4, int Tab5)
{
    cSkinDisplayMenu::SetTabs(Tab1, Tab2, Tab3, Tab4, Tab5);
    UpdateEditableWidth();
    dirtyFull_ = true;
}

void cSkinAvgDisplayMenu::Clear(void)
{
    textMode_ = false;
    detailKind_ = DetailKind::None;
    for (auto &r : rows_)
        r = RowData{};
    scrollTotal_ = 0;
    scrollOffset_ = 0;
    dirtyRowMask_ = 0;
    dirtyFull_ = true;
    dirtyHeader_ = true;
    dirtyFooter_ = true;
    dirtyScroll_ = true;
    dirtyText_ = false;
}

void cSkinAvgDisplayMenu::SetTitle(const char *Title)
{
    std::string t = Title ? Title : "";
    if (t != title_) {
        title_ = std::move(t);
        dirtyHeader_ = true;
    }
}

void cSkinAvgDisplayMenu::SetButtons(const char *Red, const char *Green, const char *Yellow, const char *Blue)
{
    std::string nb[4] = {
        Red ? Red : "",
        Green ? Green : "",
        Yellow ? Yellow : "",
        Blue ? Blue : ""
    };
    bool changed = false;
    for (int i = 0; i < 4; i++) {
        if (btn_[i] != nb[i]) {
            btn_[i] = std::move(nb[i]);
            changed = true;
        }
    }
    if (changed)
        dirtyFooter_ = true;
}

void cSkinAvgDisplayMenu::SetMessage(eMessageType Type, const char *Text)
{
    std::string nm = Text ? Text : "";
    if (msgType_ != Type || message_ != nm) {
        msgType_ = Type;
        message_ = std::move(nm);
        dirtyFooter_ = true;
    }
}

void cSkinAvgDisplayMenu::SetItem(const char *Text, int Index, bool Current, bool Selectable)
{
    if (Index < 0 || Index >= MAX_ROWS)
        return;
    textMode_ = false;
    RowData &r = rows_[Index];
    r = RowData{};
    r.kind = RowKind::Generic;
    r.text = Text ? Text : "";
    r.current = Current;
    r.selectable = Selectable;
    r.valid = true;
    dirtyRowMask_ |= (1u << Index);
    UpdateEditableWidth();
}

bool cSkinAvgDisplayMenu::SetItemChannel(const cChannel *Channel, int Index, bool Current, bool Selectable, bool WithProvider)
{
    if (!Channel || Index < 0 || Index >= MAX_ROWS)
        return false;
    textMode_ = false;
    RowData &r = rows_[Index];
    r = RowData{};
    r.kind = RowKind::Channel;
    r.current = Current;
    r.selectable = Selectable;
    r.valid = true;
    r.chGroupSep = Channel->GroupSep();
    r.chNumber = Channel->Number();
    r.chName = Channel->Name() ? Channel->Name() : "";
    if (WithProvider && Channel->Provider() && *Channel->Provider())
        r.chProvider = Channel->Provider();
    if (!r.chGroupSep) {
        r.chEncrypted = (Channel->Ca() >= CA_ENCRYPTED_MIN);
        r.chHevc = (Channel->Vpid() != 0 && Channel->Vtype() == 0x24);
        r.chRadio = (!Channel->Vpid() && (Channel->Apid(0) || Channel->Dpid(0)));
        r.chLive = (Channel->Number() == cDevice::CurrentChannel());
        /* Safe lock order: VDR holds LOCK_CHANNELS_READ, locking Schedules read is allowed. */
        LOCK_SCHEDULES_READ;
        if (const cSchedule *sched = Schedules->GetSchedule(Channel)) {
            if (const cEvent *ev = sched->GetPresentEvent()) {
                r.chNowTitle = ev->Title() ? ev->Title() : "";
                time_t now = time(nullptr);
                if (ev->Duration() > 0 && now >= ev->StartTime())
                    r.chNowPct = std::clamp(int(100LL * (now - ev->StartTime()) / ev->Duration()), 0, 100);
            }
        }
    }
    dirtyRowMask_ |= (1u << Index);
    return true;
}

bool cSkinAvgDisplayMenu::SetItemEvent(const cEvent *Event, int Index, bool Current, bool Selectable,
                                       const cChannel *Channel, bool WithDate, eTimerMatch TimerMatch,
                                       const cTimer *Timer)
{
    if (!Event || Index < 0 || Index >= MAX_ROWS)
        return false;
    textMode_ = false;
    RowData &r = rows_[Index];
    r = RowData{};
    r.kind = RowKind::Event;
    r.current = Current;
    r.selectable = Selectable;
    r.valid = true;
    r.evWithChannel = (Channel != nullptr);
    r.evWithDate = WithDate;
    if (Channel) {
        r.evChNum = Channel->Number();
        r.evChName = Channel->ShortName(true) ? Channel->ShortName(true) : (Channel->Name() ? Channel->Name() : "");
    }
    r.evDate = FormatShortDate(Event->StartTime());
    r.evTime = FormatTimeHM(Event->StartTime());
    r.evEndTime = FormatTimeHM(Event->EndTime());
    r.evTitle = Event->Title() ? Event->Title() : "";
    r.evShort = Event->ShortText() ? Event->ShortText() : "";
    r.evTimerMatch = TimerMatch;
    r.evTimerActive = Timer && Timer->HasFlags(tfActive);
    r.evTimerRecording = Timer && Timer->Recording();
    r.evVps = (Event->Vps() && Event->Vps() != Event->StartTime());
    time_t now = time(nullptr);
    if (Event->Duration() > 0 && now >= Event->StartTime() && now <= Event->EndTime())
        r.evPct = std::clamp(int(100LL * (now - Event->StartTime()) / Event->Duration()), 0, 100);
    dirtyRowMask_ |= (1u << Index);
    return true;
}

bool cSkinAvgDisplayMenu::SetItemEvent(const cEvent *Event, int Index, bool Current, bool Selectable,
                                       const cChannel *Channel, bool WithDate, eTimerMatch TimerMatch,
                                       bool TimerActive)
{
    if (!Event || Index < 0 || Index >= MAX_ROWS)
        return false;
    bool ok = SetItemEvent(Event, Index, Current, Selectable, Channel, WithDate, TimerMatch, static_cast<const cTimer *>(nullptr));
    if (ok)
        rows_[Index].evTimerActive = TimerActive;
    return ok;
}

bool cSkinAvgDisplayMenu::SetItemTimer(const cTimer *Timer, int Index, bool Current, bool Selectable)
{
    if (!Timer || Index < 0 || Index >= MAX_ROWS)
        return false;
    textMode_ = false;
    RowData &r = rows_[Index];
    r = RowData{};
    r.kind = RowKind::Timer;
    r.current = Current;
    r.selectable = Selectable;
    r.valid = true;
    if (const cChannel *ch = Timer->Channel()) {
        r.tmChNum = ch->Number();
        r.tmChName = ch->ShortName(true) ? ch->ShortName(true) : (ch->Name() ? ch->Name() : "");
    }
    r.tmDay = FormatTimerDay(Timer);
    char tbuf[32];
    snprintf(tbuf, sizeof(tbuf), "%02d:%02d–%02d:%02d",
             Timer->Start() / 100, Timer->Start() % 100,
             Timer->Stop() / 100, Timer->Stop() % 100);
    r.tmTimeRange = tbuf;
    r.tmTitle = CleanTimerFile(Timer->File());
    if (r.tmTitle.empty() && Timer->Event() && Timer->Event()->Title())
        r.tmTitle = Timer->Event()->Title();
    r.tmActive = Timer->HasFlags(tfActive);
    r.tmRecording = Timer->Recording();
    r.tmVps = Timer->HasFlags(tfVps);
    r.tmPattern = Timer->IsPatternTimer();
    r.tmFirstDay = (Timer->FirstDay() != 0);
    dirtyRowMask_ |= (1u << Index);
    return true;
}

bool cSkinAvgDisplayMenu::SetItemRecording(const cRecording *Recording, int Index, bool Current, bool Selectable,
                                           int Level, int Total, int New)
{
    if (!Recording || Index < 0 || Index >= MAX_ROWS)
        return false;
    textMode_ = false;
    RowData &r = rows_[Index];
    r = RowData{};
    r.kind = RowKind::Recording;
    r.current = Current;
    r.selectable = Selectable;
    r.valid = true;
    r.recIsFolder = (Total > 0);
    r.recTotal = Total;
    r.recNew = New;
    r.recName = ExtractRecordingLeaf(Recording->Name(), Level, r.recIsFolder);
    if (!r.recIsFolder) {
        struct tm lt;
        time_t st = Recording->Start();
        localtime_r(&st, &lt);
        char dbuf[24];
        snprintf(dbuf, sizeof(dbuf), "%02d.%02d. %02d:%02d", lt.tm_mday, lt.tm_mon + 1, lt.tm_hour, lt.tm_min);
        r.recDateTime = dbuf;
        r.recIsNew = Recording->IsNew();
        r.recIsEdited = Recording->IsEdited();
        r.recHasMarks = Recording->HasMarks();
        r.recRecording = ((Recording->IsInUse() & ruTimer) != 0);
        if (const cRecordingInfo *info = Recording->Info())
            r.recErrors = std::max(0, info->Errors());
        int lenSec = Recording->LengthInSeconds();
        if (lenSec > 0)
            r.recDuration = FormatDurationMin(lenSec);
        int res = Recording->GetResume();
        int nf = Recording->NumFrames();
        if (!r.recIsNew && res > 0 && nf > 0)
            r.recWatchPct = std::clamp(int(100LL * res / nf), 1, 100);
    }
    dirtyRowMask_ |= (1u << Index);
    return true;
}

void cSkinAvgDisplayMenu::SetScrollbar(int Total, int Offset)
{
    if (scrollTotal_ != Total || scrollOffset_ != Offset) {
        bool hadBar = (scrollTotal_ > MAX_ROWS);
        bool hasBar = (Total > MAX_ROWS);
        scrollTotal_ = Total;
        scrollOffset_ = Offset;
        dirtyScroll_ = true;
        if (hadBar != hasBar)
            dirtyFull_ = true;
    }
}

void cSkinAvgDisplayMenu::SetEvent(const cEvent *Event)
{
    if (!Event)
        return;
    sidebarMode_ = false;
    textMode_ = true;
    fixedText_ = false;
    detailKind_ = DetailKind::Event;
    detailTopLine_ = 0;

    char meta[160];
    snprintf(meta, sizeof(meta), "%s · %s – %s (%d Min.)",
             FormatDayDate(Event->StartTime()).c_str(),
             FormatTimeHM(Event->StartTime()).c_str(),
             FormatTimeHM(Event->EndTime()).c_str(),
             std::max(0, Event->Duration() / 60));
    detailMeta_ = meta;
    detailTitle_ = Event->Title() ? Event->Title() : "";
    detailSub_ = Event->ShortText() ? Event->ShortText() : "";
    detailBadge1_.clear();
    detailBadge2_.clear();
    detailRecDot_ = false;
    detailRecLabel_.clear();

    if (Event->HasTimer()) {
        detailRecDot_ = true;
        detailRecLabel_ = "Aufnahme geplant";
    }
    if (Event->Vps() && Event->Vps() != Event->StartTime()) {
        detailBadge1_ = std::string("VPS ") + *Event->GetVpsString();
        detailBadge1Bg_ = ThemeColor(clrSurfaceAlt);
        detailBadge1Fg_ = ThemeColor(clrHighlight);
    }
    if (Event->ParentalRating()) {
        detailBadge2_ = *Event->GetParentalRatingString();
        detailBadge2Bg_ = ThemeColor(clrSurfaceAlt);
        detailBadge2Fg_ = ThemeColor(clrTextSoft);
    }

    detailRawBody_ = (Event->Description() && *Event->Description())
                         ? Event->Description()
                         : "Keine Beschreibung verfügbar.";
    detailBody_.Set(detailRawBody_.c_str(), Fonts().detailBody, GetTextAreaWidth());
    dirtyFull_ = true;
}

void cSkinAvgDisplayMenu::SetRecording(const cRecording *Recording)
{
    if (!Recording)
        return;
    sidebarMode_ = false;
    textMode_ = true;
    fixedText_ = false;
    detailKind_ = DetailKind::Recording;
    detailTopLine_ = 0;

    const cRecordingInfo *info = Recording->Info();
    std::string ch = (info && info->ChannelName() && *info->ChannelName()) ? info->ChannelName() : "";
    std::string meta = FormatDayDate(Recording->Start()) + " · " + FormatTimeHM(Recording->Start());
    if (!ch.empty())
        meta += " · " + ch;
    int lenSec = Recording->LengthInSeconds();
    if (lenSec > 0)
        meta += " · " + FormatDurationMin(lenSec);
    int sizeMB = Recording->FileSizeMB();
    if (sizeMB > 0) {
        char sb[32];
        if (sizeMB >= 1024)
            snprintf(sb, sizeof(sb), " · %.1f GB", sizeMB / 1024.0);
        else
            snprintf(sb, sizeof(sb), " · %d MB", sizeMB);
        meta += sb;
    }
    detailMeta_ = meta;
    detailTitle_ = (info && info->Title() && *info->Title())
                       ? info->Title()
                       : ExtractRecordingLeaf(Recording->Name(), -1, false);
    detailSub_ = (info && info->ShortText()) ? info->ShortText() : "";

    detailBadge1_.clear();
    detailBadge2_.clear();
    detailRecDot_ = ((Recording->IsInUse() & ruTimer) != 0);
    detailRecLabel_ = detailRecDot_ ? "Aufnahme läuft" : "";

    if (info && info->Errors() > 0) {
        char eb[32];
        snprintf(eb, sizeof(eb), "%d Fehler", info->Errors());
        detailBadge1_ = eb;
        detailBadge1Bg_ = ThemeColor(clrMessageErrorBg);
        detailBadge1Fg_ = ThemeColor(clrButtonRed);
    } else if (Recording->HasMarks() || Recording->IsEdited()) {
        detailBadge1_ = Recording->IsEdited() ? "Geschnitten" : "Schnittmarken";
        detailBadge1Bg_ = ThemeColor(clrSurfaceAlt);
        detailBadge1Fg_ = ThemeColor(clrHighlight);
    }

    if (Recording->IsNew()) {
        detailBadge2_ = "NEU";
        detailBadge2Bg_ = ThemeColor(clrHighlight);
        detailBadge2Fg_ = ThemeColor(clrTextActive);
    } else if (info && info->GetEvent() && info->GetEvent()->ParentalRating()) {
        detailBadge2_ = *info->GetEvent()->GetParentalRatingString();
        detailBadge2Bg_ = ThemeColor(clrSurfaceAlt);
        detailBadge2Fg_ = ThemeColor(clrTextSoft);
    }

    std::string body = (info && info->Description() && *info->Description())
                           ? info->Description()
                           : "Keine Beschreibung verfügbar.";
    if (info) {
        cString fp = info->FrameParams();
        if (*fp) {
            body += "\n\nFormat: ";
            body += *fp;
        }
    }
    detailRawBody_ = std::move(body);
    detailBody_.Set(detailRawBody_.c_str(), Fonts().detailBody, GetTextAreaWidth());
    dirtyFull_ = true;
}

void cSkinAvgDisplayMenu::SetText(const char *Text, bool FixedFont)
{
    sidebarMode_ = false;
    textMode_ = true;
    fixedText_ = FixedFont;
    detailKind_ = DetailKind::Text;
    detailTopLine_ = 0;
    detailMeta_.clear();
    detailTitle_.clear();
    detailSub_.clear();
    detailBadge1_.clear();
    detailBadge2_.clear();
    detailRecDot_ = false;
    detailRecLabel_.clear();
    detailRawBody_ = Text ? Text : "";
    const cFont *f = FixedFont ? Fonts().fixedBody : Fonts().detailBody;
    detailBody_.Set(detailRawBody_.c_str(), f, GetTextAreaWidth());
    dirtyFull_ = true;
}

void cSkinAvgDisplayMenu::Scroll(bool Up, bool Page)
{
    if (!textMode_)
        return;
    int step = Page ? std::max(1, detailVisLines_ - 1) : 1;
    int maxTop = std::max(0, detailBody_.Lines() - std::max(1, detailVisLines_));
    int next = std::clamp(detailTopLine_ + (Up ? -step : step), 0, maxTop);
    if (next != detailTopLine_) {
        detailTopLine_ = next;
        dirtyText_ = true;
    }
}

int cSkinAvgDisplayMenu::GetTextAreaWidth(void) const
{
    return OSD_W - 2 * MARGIN_X - 18;
}

const cFont *cSkinAvgDisplayMenu::GetTextAreaFont(bool FixedFont) const
{
    Fonts().Ensure(OSD_H);
    if (FixedFont)
        return Fonts().fixedBody;
    return textMode_ ? Fonts().detailBody : Fonts().itemBold;
}

void cSkinAvgDisplayMenu::RefreshMainContext()
{
    mainLiveChan_.clear();
    mainActiveTimers_ = 0;
    mainRecTimers_ = 0;
    mainRecTotal_ = 0;
    mainRecNew_ = 0;
    mainCardValid_ = false;
    mainCardIsRec_ = false;
    mainCardKicker_.clear();
    mainCardTitle_.clear();
    mainCardBody_.clear();

    /* Strict VDR global lock order: Timers -> Channels -> Recordings -> Schedules */
    std::string activeRecName;
    std::string activeRecChan;
    std::string activeRecEnd;
    {
        LOCK_TIMERS_READ;
        for (const cTimer *t = Timers->First(); t; t = Timers->Next(t)) {
            if (t->HasFlags(tfActive))
                mainActiveTimers_++;
            if (t->Recording()) {
                mainRecTimers_++;
                if (activeRecName.empty()) {
                    activeRecName = CleanTimerFile(t->File());
                    if (t->Channel() && t->Channel()->Name())
                        activeRecChan = t->Channel()->Name();
                    char eb[16];
                    snprintf(eb, sizeof(eb), "%02d:%02d", t->Stop() / 100, t->Stop() % 100);
                    activeRecEnd = eb;
                }
            }
        }
    }
    {
        LOCK_CHANNELS_READ;
        if (const cChannel *ch = Channels->GetByNumber(cDevice::CurrentChannel())) {
            mainLiveChan_ = ch->Name() ? ch->Name() : "";
            if (mainRecTimers_ == 0) {
                LOCK_SCHEDULES_READ;
                if (const cSchedule *sched = Schedules->GetSchedule(ch)) {
                    const cEvent *follow = sched->GetFollowingEvent();
                    const cEvent *pres = sched->GetPresentEvent();
                    const cEvent *show = follow ? follow : pres;
                    if (show) {
                        mainCardValid_ = true;
                        mainCardIsRec_ = false;
                        if (follow) {
                            mainCardKicker_ = "Gleich um " + FormatTimeHM(follow->StartTime()) + " auf " + mainLiveChan_;
                        } else {
                            mainCardKicker_ = "Läuft auf " + mainLiveChan_;
                        }
                        mainCardTitle_ = show->Title() ? show->Title() : "";
                        if (show->ShortText() && *show->ShortText())
                            mainCardBody_ = show->ShortText();
                        else if (show->Description() && *show->Description())
                            mainCardBody_ = show->Description();
                    }
                }
            }
        }
    }
    {
        LOCK_RECORDINGS_READ;
        for (const cRecording *rec = Recordings->First(); rec; rec = Recordings->Next(rec)) {
            mainRecTotal_++;
            if (rec->IsNew())
                mainRecNew_++;
        }
    }

    if (mainRecTimers_ > 0) {
        mainCardValid_ = true;
        mainCardIsRec_ = true;
        if (mainRecTimers_ == 1)
            mainCardKicker_ = "Aufnahme läuft" + (activeRecChan.empty() ? "" : (" · " + activeRecChan));
        else {
            char kb[48];
            snprintf(kb, sizeof(kb), "%d Aufnahmen aktiv", mainRecTimers_);
            mainCardKicker_ = kb;
        }
        mainCardTitle_ = activeRecName.empty() ? "Aufnahme" : activeRecName;
        mainCardBody_ = activeRecEnd.empty() ? "" : ("Läuft bis " + activeRecEnd + " Uhr");
    }
}

const cFont *cSkinAvgDisplayMenu::LayoutButtons(int x0, int w, ButtonSlot out[4]) const
{
    const int dotSpace = 19; /* 12px dot + 7px gap */
    const int minGap = sidebarMode_ ? 8 : 16;
    int active = 0;
    for (int i = 0; i < 4; i++) {
        out[i] = ButtonSlot{};
        if (!btn_[i].empty())
            active++;
    }
    if (active == 0)
        return Fonts().btn[0];

    const cFont *chosen = Fonts().btn[4];
    int need[4] = {0, 0, 0, 0};
    for (int fi = 0; fi < 5; fi++) {
        const cFont *f = Fonts().btn[fi];
        int sum = 0;
        for (int i = 0; i < 4; i++) {
            need[i] = btn_[i].empty() ? 0 : (dotSpace + f->Width(btn_[i].c_str()) + 2);
            sum += need[i];
        }
        if (sum + minGap * std::max(0, active - 1) <= w) {
            chosen = f;
            break;
        }
    }
    int sum = 0;
    for (int i = 0; i < 4; i++) {
        need[i] = btn_[i].empty() ? 0 : (dotSpace + chosen->Width(btn_[i].c_str()) + 2);
        sum += need[i];
    }

    int gap = sidebarMode_ ? 12 : 24;
    if (active > 1 && sum + gap * (active - 1) > w)
        gap = std::max(6, (w - sum) / (active - 1));

    int curX = x0;
    int remNeed = sum;
    int seen = 0;
    for (int i = 0; i < 4; i++) {
        if (btn_[i].empty())
            continue;
        seen++;
        int remainingRight = (x0 + w) - curX;
        int reserveAfter = (seen < active) ? ((remNeed - need[i]) + gap * (active - seen)) : 0;
        int maxForThis = std::max(dotSpace + 24, remainingRight - reserveAfter);
        int useW = std::min(need[i], maxForThis);
        if (seen == active)
            useW = std::min(need[i], std::max(dotSpace + 24, remainingRight));
        out[i].visible = true;
        out[i].x = curX;
        out[i].availW = useW;
        curX += useW + gap;
        remNeed -= need[i];
    }
    return chosen;
}

void cSkinAvgDisplayMenu::DrawFrame(cPixmap *pm)
{
    pm->Clear();
    int pw = PanelWidth();
    tColor bg = ThemeColor(clrBackgroundOSD);
    pm->DrawRectangle(cRect(0, 0, pw, OSD_H), bg);
    if (sidebarMode_) {
        pm->DrawRectangle(cRect(pw - 1, 0, 1, OSD_H), ThemeColor(clrBorder));
    }
}

void cSkinAvgDisplayMenu::DrawHeader(cPixmap *pm)
{
    int pw = PanelWidth();
    tColor bg = ThemeColor(clrBackgroundOSD);
    pm->DrawRectangle(cRect(0, 0, pw - (sidebarMode_ ? 1 : 0), ListTop() - 2), bg);

    int hx = MARGIN_X;
    int hr = pw - MARGIN_X;
    int hy = MARGIN_TOP;

    Shapes().DrawIcon(pm, IconKind::Pulse, hx, hy + 6, ThemeColor(clrHighlight), bg);

    std::string clk = NowClock();
    lastClock_ = clk;
    int clkW = Fonts().headClock->Width(clk.c_str()) + 4;
    pm->DrawText(cPoint(hr - clkW, hy + 4), clk.c_str(), ThemeColor(clrText), bg,
                 Fonts().headClock, clkW, Fonts().headClock->Height(), taRight);

    /* Optional sort mode badge on right before clock (full-width lists only) */
    int titleRight = hr - clkW - 12;
    if (!sidebarMode_ && !textMode_ && sortMode_ != msmUnknown) {
        const char *sm = nullptr;
        switch (sortMode_) {
            case msmNumber:   sm = "Nr."; break;
            case msmName:     sm = "Name"; break;
            case msmTime:     sm = "Zeit"; break;
            case msmProvider: sm = "Anbieter"; break;
            default: break;
        }
        if (sm) {
            int pwBadge = Fonts().tinyBold->Width(sm) + 12;
            int bx = titleRight - pwBadge;
            DrawPill(pm, bx, hy + 7, 18, sm, ThemeColor(clrTextSoft), ThemeColor(clrSurface), bg, Fonts().tinyBold);
            titleRight = bx - 10;
        }
    }

    std::string displayTitle = title_;
    if (sidebarMode_) {
        if (displayTitle.empty() || displayTitle.rfind("VDR", 0) == 0)
            displayTitle = PRODUKT_NAME_VERSION;
    }
    int tx = hx + 32;
    int maxTW = std::max(40, titleRight - tx);
    std::string fitted = FitText(displayTitle, maxTW, Fonts().headTitle);
    pm->DrawText(cPoint(tx, hy), fitted.c_str(), ThemeColor(clrText), bg,
                 Fonts().headTitle, maxTW, HEADER_H, taLeft);

    if (!sidebarMode_)
        pm->DrawRectangle(cRect(hx, hy + HEADER_H + 5, hr - hx, 1), ThemeColor(clrBorder));
}

void cSkinAvgDisplayMenu::DrawClockOnly(cPixmap *pm)
{
    int pw = PanelWidth();
    tColor bg = ThemeColor(clrBackgroundOSD);
    int hr = pw - MARGIN_X;
    int hy = MARGIN_TOP;
    std::string clk = NowClock();
    lastClock_ = clk;
    int clkW = std::max(72, Fonts().headClock->Width(clk.c_str()) + 8);
    pm->DrawRectangle(cRect(hr - clkW, hy + 4, clkW, Fonts().headClock->Height() + 2), bg);
    pm->DrawText(cPoint(hr - clkW, hy + 4), clk.c_str(), ThemeColor(clrText), bg,
                 Fonts().headClock, clkW, Fonts().headClock->Height(), taRight);
}

void cSkinAvgDisplayMenu::DrawFooter(cPixmap *pm)
{
    int pw = PanelWidth();
    int fy = FooterY();
    int hx = MARGIN_X;
    int hr = pw - MARGIN_X;
    tColor bg = ThemeColor(clrBackgroundOSD);

    pm->DrawRectangle(cRect(0, fy - 2, pw - (sidebarMode_ ? 1 : 0), OSD_H - fy + 2), bg);
    pm->DrawRectangle(cRect(hx, fy, hr - hx, 1), ThemeColor(clrBorder));

    if (!message_.empty()) {
        DrawMessageBanner(pm, hx, fy + 5, hr - hx, FOOTER_H - 4, 6, msgType_, message_, Fonts().subBold, bg);
        return;
    }

    static const int dotClrIds[4] = {clrButtonRed, clrButtonGreen, clrButtonYellow, clrButtonBlue};
    ButtonSlot slots[4];
    const cFont *bf = LayoutButtons(hx, hr - hx, slots);
    int cy = fy + 8 + (FOOTER_H - 8) / 2;
    int textY = std::max(fy + 3, cy - bf->Height() / 2);

    for (int i = 0; i < 4; i++) {
        if (!slots[i].visible)
            continue;
        int bx = slots[i].x;
        Shapes().DrawDot(pm, bx + 6, cy, 6, 6, ThemeColor(dotClrIds[i]), bg);
        int tw = std::max(12, slots[i].availW - 19);
        std::string fitted = FitText(btn_[i], tw, bf);
        pm->DrawText(cPoint(bx + 19, textY), fitted.c_str(), ThemeColor(clrTextMuted), bg,
                     bf, tw, bf->Height(), taLeft);
    }
}

void cSkinAvgDisplayMenu::DrawScrollbarArea(cPixmap *pm)
{
    if (textMode_)
        return;
    int pw = PanelWidth();
    int sbX = pw - 10;
    int sbY = ListTop();
    int sbH = MAX_ROWS * (RowHeight() + RowGap()) - RowGap();
    tColor bg = ThemeColor(clrBackgroundOSD);

    pm->DrawRectangle(cRect(sbX - 2, sbY, 8, sbH), bg);
    if (scrollTotal_ > MAX_ROWS) {
        Shapes().FillRoundedRect(pm, sbX, sbY, 4, sbH, 2, ThemeColor(clrBorder), bg);
        int th = std::max(22, sbH * MAX_ROWS / scrollTotal_);
        int denom = std::max(1, scrollTotal_ - MAX_ROWS);
        int off = std::clamp(scrollOffset_, 0, denom);
        int ty = sbY + (sbH - th) * off / denom;
        Shapes().FillRoundedRect(pm, sbX, ty, 4, th, 2, ThemeColor(clrHighlight), ThemeColor(clrBorder));
    }
}

void cSkinAvgDisplayMenu::DrawMainCard(cPixmap *pm)
{
    if (!sidebarMode_ || !mainCardValid_)
        return;
    int cx = 392;
    int cw = OSD_W - cx - 18; /* 310 px */
    int ch = 114;
    int cy = OSD_H - 22 - ch;
    tColor cardBg = ThemeColor(clrPanelCard);

    Shapes().FillRoundedRect(pm, cx, cy, cw, ch, 10, cardBg, clrTransparent);

    int ix = cx + 16;
    int iw = cw - 32;
    int iy = cy + 14;

    if (mainCardIsRec_) {
        Shapes().DrawDot(pm, ix + 5, iy + 9, 5, 5, ThemeColor(clrRecActive), cardBg);
        std::string kicker = FitText(mainCardKicker_, iw - 18, Fonts().smallBold);
        pm->DrawText(cPoint(ix + 16, iy), kicker.c_str(), ThemeColor(clrRecText), cardBg,
                     Fonts().smallBold, iw - 18, Fonts().smallBold->Height(), taLeft);
    } else {
        std::string kicker = FitText(mainCardKicker_, iw, Fonts().smallBold);
        pm->DrawText(cPoint(ix, iy), kicker.c_str(), ThemeColor(clrHighlight), cardBg,
                     Fonts().smallBold, iw, Fonts().smallBold->Height(), taLeft);
    }
    iy += 22;

    std::string title = FitText(mainCardTitle_, iw, Fonts().detailTitle);
    pm->DrawText(cPoint(ix, iy), title.c_str(), ThemeColor(clrText), cardBg,
                 Fonts().detailTitle, iw, Fonts().detailTitle->Height(), taLeft);
    iy += 28;

    if (!mainCardBody_.empty()) {
        cTextWrapper wrap(mainCardBody_.c_str(), Fonts().smallReg, iw);
        int lh = Fonts().smallReg->Height() + 2;
        for (int line = 0; line < 2 && line < wrap.Lines(); line++) {
            std::string ln = wrap.GetLine(line) ? wrap.GetLine(line) : "";
            if (line == 1 && wrap.Lines() > 2)
                ln = FitText(ln + "...", iw, Fonts().smallReg);
            pm->DrawText(cPoint(ix, iy + line * lh), ln.c_str(), ThemeColor(clrTextMuted), cardBg,
                         Fonts().smallReg, iw, lh, taLeft);
        }
    }
}

void cSkinAvgDisplayMenu::DrawEmptyState(cPixmap *pm)
{
    int pw = PanelWidth();
    const char *msg = "Keine Einträge vorhanden";
    switch (MenuCategory()) {
        case mcChannel:      msg = "Keine Kanäle in der Kanalliste"; break;
        case mcSchedule:
        case mcScheduleNow:
        case mcScheduleNext: msg = "Keine Programmdaten verfügbar"; break;
        case mcTimer:        msg = "Keine Timer geplant"; break;
        case mcRecording:
        case mcRecordingDel: msg = "Keine Aufnahmen vorhanden"; break;
        case mcCommand:      msg = "Keine Befehle eingerichtet"; break;
        default: break;
    }
    int midY = ListTop() + (MAX_ROWS * (RowHeight() + RowGap())) / 2 - Fonts().itemReg->Height() / 2;
    pm->DrawText(cPoint(MARGIN_X, midY), msg, ThemeColor(clrTextSoft), ThemeColor(clrBackgroundOSD),
                 Fonts().itemReg, pw - 2 * MARGIN_X, Fonts().itemReg->Height(), taCenter);
}

void cSkinAvgDisplayMenu::DrawRowGeneric(cPixmap *pm, const RowData &r, int rx, int ry, int rw, int rh, tColor bg)
{
    tColor fg = r.current ? ThemeColor(clrTextActive) : (r.selectable ? ThemeColor(clrText) : ThemeColor(clrTextSoft));
    const cFont *rf = r.current ? Fonts().itemHeavy : (sidebarMode_ ? Fonts().itemBold : Fonts().itemReg);
    int tx = rx + 14;
    int textRight = rx + rw - 14;
    int availW = std::max(40, textRight - tx);

    bool hasTab = (r.text.find('\t') != std::string::npos);
    if (!hasTab) {
        /* Main Menu: show subtle right-side hint matching Main.png */
        std::string hint;
        if (sidebarMode_) {
            std::string label = StripHotkeyPrefix(r.text);
            if (label == "Kanäle" || label == "Fernsehen" || label == "Channels")
                hint = mainLiveChan_;
            else if (label == "Timer" || label == "Timers") {
                if (mainRecTimers_ > 0) {
                    char hb[32];
                    snprintf(hb, sizeof(hb), "%d aktiv", mainRecTimers_);
                    hint = hb;
                } else if (mainActiveTimers_ > 0) {
                    char hb[32];
                    snprintf(hb, sizeof(hb), "%d geplant", mainActiveTimers_);
                    hint = hb;
                }
            } else if (label == "Aufnahmen" || label == "Aufzeichnungen" || label == "Recordings") {
                if (mainRecNew_ > 0) {
                    char hb[32];
                    snprintf(hb, sizeof(hb), "%d neu", mainRecNew_);
                    hint = hb;
                } else if (mainRecTotal_ > 0) {
                    char hb[32];
                    snprintf(hb, sizeof(hb), "%d", mainRecTotal_);
                    hint = hb;
                }
            }
        }
        int labelW = availW;
        if (!hint.empty()) {
            int maxHintW = std::min(126, availW / 3);
            std::string fh = FitText(hint, maxHintW, Fonts().smallReg);
            int hw = Fonts().smallReg->Width(fh.c_str()) + 2;
            tColor hCol = r.current ? ThemeColor(clrTextActiveSoft) : ThemeColor(clrTextSoft);
            pm->DrawText(cPoint(textRight - hw, ry + (rh - Fonts().smallReg->Height()) / 2),
                         fh.c_str(), hCol, bg, Fonts().smallReg, hw, Fonts().smallReg->Height(), taRight);
            labelW = std::max(60, availW - hw - 10);
        }
        std::string fitted = FitText(r.text, labelW, rf);
        pm->DrawText(cPoint(tx, ry + (rh - rf->Height()) / 2),
                     fitted.c_str(), fg, bg, rf, labelW, rf->Height(), taLeft);
        return;
    }

    /* Split tab-separated columns */
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos <= r.text.size() && static_cast<int>(parts.size()) < MaxTabs) {
        size_t next = r.text.find('\t', pos);
        parts.push_back((next == std::string::npos) ? r.text.substr(pos) : r.text.substr(pos, next - pos));
        if (next == std::string::npos) break;
        pos = next + 1;
    }
    int ncols = static_cast<int>(parts.size());
    bool setup = IsSetupOrEditMenu();

    if (ncols == 2) {
        int col1 = ComputeTabCol1(availW);
        int col0W = std::max(40, col1 - 12);
        int col1W = std::max(40, availW - col1);
        tColor fg0 = fg;
        tColor fg1 = r.current ? ThemeColor(clrTextActive) : (setup ? ThemeColor(clrHighlight) : ThemeColor(clrTextMuted));
        const cFont *f0 = r.current ? Fonts().itemBold : Fonts().itemReg;
        const cFont *f1 = r.current ? Fonts().itemHeavy : (setup ? Fonts().itemBold : Fonts().itemReg);

        if (!parts[0].empty()) {
            std::string s0 = FitText(parts[0], col0W, f0);
            pm->DrawText(cPoint(tx, ry + (rh - f0->Height()) / 2), s0.c_str(), fg0, bg, f0, col0W, f0->Height(), taLeft);
        }
        if (!parts[1].empty()) {
            std::string s1 = FitText(parts[1], col1W, f1);
            pm->DrawText(cPoint(tx + col1, ry + (rh - f1->Height()) / 2), s1.c_str(), fg1, bg, f1, col1W, f1->Height(), taLeft);
        }
        return;
    }

    /* Multi-column generic rows: scale tabs smoothly inside availW */
    int tabPos[MaxTabs] = {0};
    for (int c = 1; c < ncols; c++) {
        tabPos[c] = Tab(c);
        if (tabPos[c] <= tabPos[c - 1])
            tabPos[c] = tabPos[c - 1] + 64;
    }
    int maxLastX = std::max(100, availW - 140);
    if (ncols > 1 && tabPos[ncols - 1] > maxLastX) {
        int rawMax = std::max(1, tabPos[ncols - 1]);
        for (int c = 1; c < ncols; c++)
            tabPos[c] = tabPos[c] * maxLastX / rawMax;
    }
    for (int col = 0; col < ncols; col++) {
        if (parts[col].empty()) continue;
        int cx = tx + tabPos[col];
        int nextX = (col + 1 < ncols) ? (tx + tabPos[col + 1] - 8) : textRight;
        int cw = std::min(textRight, nextX) - cx;
        if (cw < 16 || cx >= textRight) continue;
        tColor cFg = fg;
        if (!r.current && col == 0)
            cFg = ThemeColor(clrTextSoft);
        const cFont *cf = (col == 0) ? Fonts().subReg : rf;
        std::string fitted = FitText(parts[col], cw, cf);
        pm->DrawText(cPoint(cx, ry + (rh - cf->Height()) / 2), fitted.c_str(), cFg, bg, cf, cw, cf->Height(), taLeft);
    }
}

void cSkinAvgDisplayMenu::DrawRowChannel(cPixmap *pm, const RowData &r, int rx, int ry, int rw, int rh, tColor bg)
{
    if (r.chGroupSep) {
        tColor lineCol = ThemeColor(clrBorder);
        tColor textCol = ThemeColor(clrHighlight);
        std::string label = FitText(r.chName, rw - 60, Fonts().subBold);
        int lw = Fonts().subBold->Width(label.c_str());
        int tx = rx + 14;
        int ty = ry + (rh - Fonts().subBold->Height()) / 2;
        pm->DrawText(cPoint(tx, ty), label.c_str(), textCol, bg, Fonts().subBold, lw, Fonts().subBold->Height(), taLeft);
        int lx = tx + lw + 12;
        if (lx < rx + rw - 14)
            pm->DrawRectangle(cRect(lx, ry + rh / 2, rx + rw - 14 - lx, 1), lineCol);
        return;
    }

    tColor fg = r.current ? ThemeColor(clrTextActive) : ThemeColor(clrText);
    tColor soft = r.current ? ThemeColor(clrTextActiveSoft) : ThemeColor(clrTextSoft);
    tColor accent = r.current ? ThemeColor(clrTextActive) : ThemeColor(clrHighlight);

    /* Right side: optional progress bar + icons (live, encrypted, radio) */
    int rightEdge = rx + rw - 12;
    if (r.chNowPct >= 0) {
        int bw = 54;
        int bx = rightEdge - bw;
        tColor track = r.current ? ThemeColor(clrHighlightTrack) : ThemeColor(clrBorder);
        DrawProgressBar(pm, bx, ry + (rh - 5) / 2, bw, 5, r.chNowPct, accent, track, bg);
        rightEdge = bx - 10;
    }
    if (r.chLive) {
        rightEdge -= 20;
        Shapes().DrawIcon(pm, IconKind::SignalBars, rightEdge, ry + (rh - 14) / 2, accent, bg);
        rightEdge -= 6;
    }
    if (r.chEncrypted) {
        rightEdge -= 14;
        Shapes().DrawIcon(pm, IconKind::Lock, rightEdge, ry + (rh - 14) / 2, soft, bg);
        rightEdge -= 6;
    }
    if (r.chHevc) {
        int pw = Fonts().tinyBold->Width("HEVC") + 10;
        rightEdge -= pw;
        tColor pBg = r.current ? ThemeColor(clrTextActive) : 0xFF4D3B10;
        tColor pFg = r.current ? ThemeColor(clrHighlight) : 0xFFFFF8E1;
        DrawPill(pm, rightEdge, ry + (rh - 18) / 2, 18, "HEVC", pFg, pBg, bg, Fonts().tinyBold);
        rightEdge -= 6;
    }
    if (r.chRadio) {
        rightEdge -= 16;
        Shapes().DrawIcon(pm, IconKind::Radio, rightEdge, ry + (rh - 14) / 2, soft, bg);
        rightEdge -= 6;
    }

    /* Col 1: Channel number (right-aligned for 1..9999) */
    char nb[16];
    snprintf(nb, sizeof(nb), "%d", r.chNumber);
    int numX = rx + 10;
    int numW = 48;
    pm->DrawText(cPoint(numX, ry + (rh - Fonts().subBold->Height()) / 2), nb, soft, bg,
                 Fonts().subBold, numW, Fonts().subBold->Height(), taRight);

    /* Col 2: Channel name (+ optional provider) */
    int nameX = numX + numW + 12;
    std::string fullName = r.chProvider.empty() ? r.chName : (r.chName + " (" + r.chProvider + ")");
    int nameW = r.chNowTitle.empty() ? std::max(80, rightEdge - nameX) : std::min(190, std::max(120, (rightEdge - nameX) * 44 / 100));
    const cFont *nf = r.current ? Fonts().itemHeavy : Fonts().itemBold;
    std::string fitName = FitText(fullName, nameW, nf);
    pm->DrawText(cPoint(nameX, ry + (rh - nf->Height()) / 2), fitName.c_str(), fg, bg, nf, nameW, nf->Height(), taLeft);

    /* Col 3: Current EPG event title */
    if (!r.chNowTitle.empty()) {
        int evX = nameX + nameW + 12;
        int evW = rightEdge - evX;
        if (evW > 40) {
            const cFont *ef = r.current ? Fonts().subBold : Fonts().subReg;
            tColor evCol = r.current ? ThemeColor(clrTextActiveSoft) : ThemeColor(clrTextMuted);
            std::string fitEv = FitText(r.chNowTitle, evW, ef);
            pm->DrawText(cPoint(evX, ry + (rh - ef->Height()) / 2), fitEv.c_str(), evCol, bg, ef, evW, ef->Height(), taLeft);
        }
    }
}

void cSkinAvgDisplayMenu::DrawRowEvent(cPixmap *pm, const RowData &r, int rx, int ry, int rw, int rh, tColor bg)
{
    tColor fg = r.current ? ThemeColor(clrTextActive) : ThemeColor(clrText);
    tColor soft = r.current ? ThemeColor(clrTextActiveSoft) : ThemeColor(clrTextSoft);
    tColor accent = r.current ? ThemeColor(clrTextActive) : ThemeColor(clrHighlight);
    tColor track = r.current ? ThemeColor(clrHighlightTrack) : ThemeColor(clrBorder);

    /* Right column: time range + progress bar (matching A-Programm.png!) */
    int rightEdge = rx + rw - 12;
    int timeColW = 104;
    int timeX = rightEdge - timeColW;
    std::string range = r.evTime + " – " + r.evEndTime;
    if (r.evPct >= 0) {
        pm->DrawText(cPoint(timeX, ry + 5), range.c_str(), r.current ? fg : ThemeColor(clrTextMuted), bg,
                     Fonts().smallReg, timeColW, Fonts().smallReg->Height(), taRight);
        DrawProgressBar(pm, timeX + 10, ry + rh - 12, timeColW - 10, 5, r.evPct, accent, track, bg);
    } else {
        pm->DrawText(cPoint(timeX, ry + (rh - Fonts().smallReg->Height()) / 2), range.c_str(), soft, bg,
                     Fonts().smallReg, timeColW, Fonts().smallReg->Height(), taRight);
    }
    rightEdge = timeX - 10;

    /* Optional VPS / Timer status icons to the left of time column */
    if (r.evVps) {
        int pw = Fonts().tinyBold->Width("VPS") + 10;
        rightEdge -= pw;
        tColor pBg = r.current ? ThemeColor(clrTextActive) : ThemeColor(clrSurfaceAlt);
        tColor pFg = r.current ? ThemeColor(clrHighlight) : ThemeColor(clrTextSoft);
        DrawPill(pm, rightEdge, ry + (rh - 18) / 2, 18, "VPS", pFg, pBg, bg, Fonts().tinyBold);
        rightEdge -= 6;
    }
    if (r.evTimerRecording || r.evTimerMatch != tmNone) {
        if (r.evTimerRecording) {
            int pw = Fonts().tinyBold->Width("Läuft") + 12;
            rightEdge -= pw;
            DrawPill(pm, rightEdge, ry + (rh - 18) / 2, 18, "Läuft",
                     ThemeColor(clrTextActive), ThemeColor(clrRecActive), bg, Fonts().tinyBold);
            rightEdge -= 6;
            int ix = rightEdge - 14;
            Shapes().DrawDot(pm, ix + 7, ry + rh / 2, 6, 6, ThemeColor(clrRecActive), bg);
            rightEdge = ix - 8;
        } else {
            int ix = rightEdge - 14;
            int iy = ry + (rh - 14) / 2;
            if (r.evTimerMatch == tmFull && r.evTimerActive) {
                Shapes().DrawDot(pm, ix + 7, ry + rh / 2, 5, 5, ThemeColor(clrRecActive), bg);
            } else if (r.evTimerMatch == tmPartial && r.evTimerActive) {
                Shapes().DrawIcon(pm, IconKind::TimerHalf, ix, iy, ThemeColor(clrRecActive), bg);
            } else {
                tColor offCol = r.current ? ThemeColor(clrBorder) : ThemeColor(clrTextSoft);
                Shapes().DrawIcon(pm, IconKind::TimerHollow, ix, iy, offCol, bg);
            }
            rightEdge = ix - 8;
        }
    }

    int x = rx + 12;
    if (r.evWithChannel) {
        /* Channel number + Channel name + Event title */
        char nb[16];
        snprintf(nb, sizeof(nb), "%d", r.evChNum);
        pm->DrawText(cPoint(x, ry + (rh - Fonts().smallBold->Height()) / 2), nb, soft, bg,
                     Fonts().smallBold, 36, Fonts().smallBold->Height(), taRight);
        x += 44;

        int chW = 132;
        std::string fitCh = FitText(r.evChName, chW, Fonts().subBold);
        pm->DrawText(cPoint(x, ry + (rh - Fonts().subBold->Height()) / 2), fitCh.c_str(), fg, bg,
                     Fonts().subBold, chW, Fonts().subBold->Height(), taLeft);
        x += chW + 10;
    } else if (r.evWithDate) {
        int dw = 78;
        pm->DrawText(cPoint(x, ry + (rh - Fonts().smallReg->Height()) / 2), r.evDate.c_str(), soft, bg,
                     Fonts().smallReg, dw, Fonts().smallReg->Height(), taLeft);
        x += dw + 8;
    } else {
        int dw = 74;
        pm->DrawText(cPoint(x, ry + (rh - Fonts().smallReg->Height()) / 2), r.evDate.c_str(), soft, bg,
                     Fonts().smallReg, dw, Fonts().smallReg->Height(), taLeft);
        x += dw + 8;
    }

    int titleW = std::max(40, rightEdge - x);
    const cFont *tf = r.current ? Fonts().itemHeavy : Fonts().itemReg;
    std::string displayTitle = r.evTitle;
    if (!r.evShort.empty() && Fonts().itemReg->Width(displayTitle.c_str()) + 60 < titleW)
        displayTitle += " – " + r.evShort;
    std::string fitTitle = FitText(displayTitle, titleW, tf);
    pm->DrawText(cPoint(x, ry + (rh - tf->Height()) / 2), fitTitle.c_str(), fg, bg, tf, titleW, tf->Height(), taLeft);
}

void cSkinAvgDisplayMenu::DrawRowTimer(cPixmap *pm, const RowData &r, int rx, int ry, int rw, int rh, tColor bg)
{
    tColor fg = r.current ? ThemeColor(clrTextActive) : (r.tmActive ? ThemeColor(clrText) : ThemeColor(clrTextSoft));
    tColor soft = r.current ? ThemeColor(clrTextActiveSoft) : ThemeColor(clrTextSoft);

    /* Running recording accent stripe on left edge of row */
    if (r.tmRecording) {
        Shapes().FillRoundedRect(pm, rx + 3, ry + 4, 4, rh - 8, 2, ThemeColor(clrRecActive), bg);
    }

    /* Status indicator on left:
     * - Running recording: solid red dot + left accent + "Läuft" badge
     * - Active planned timer: red ring (same matrix red #FF4D55)
     * - Disabled timer: gray ring */
    int x = rx + 12;
    if (r.tmRecording) {
        Shapes().DrawDot(pm, x + 7, ry + rh / 2, 6, 6, ThemeColor(clrRecActive), bg);
    } else if (r.tmActive) {
        Shapes().DrawIcon(pm, IconKind::TimerHollow, x, ry + (rh - 14) / 2, ThemeColor(clrRecActive), bg);
    } else {
        tColor offCol = r.current ? ThemeColor(clrBorder) : ThemeColor(clrTextSoft);
        Shapes().DrawIcon(pm, IconKind::TimerHollow, x, ry + (rh - 14) / 2, offCol, bg);
    }
    x += 22;

    /* Channel number + short name */
    char nb[16];
    snprintf(nb, sizeof(nb), "%d", r.tmChNum);
    pm->DrawText(cPoint(x, ry + (rh - Fonts().smallBold->Height()) / 2), nb, soft, bg,
                 Fonts().smallBold, 34, Fonts().smallBold->Height(), taRight);
    x += 40;

    int chW = 112;
    std::string fitCh = FitText(r.tmChName, chW, Fonts().subBold);
    pm->DrawText(cPoint(x, ry + (rh - Fonts().subBold->Height()) / 2), fitCh.c_str(), fg, bg,
                 Fonts().subBold, chW, Fonts().subBold->Height(), taLeft);
    x += chW + 10;

    /* Right side: Day + Time range + optional Läuft / VPS badge */
    int rightEdge = rx + rw - 12;
    int timeW = 92;
    pm->DrawText(cPoint(rightEdge - timeW, ry + (rh - Fonts().smallBold->Height()) / 2),
                 r.tmTimeRange.c_str(), r.current ? fg : ThemeColor(clrTextMuted), bg,
                 Fonts().smallBold, timeW, Fonts().smallBold->Height(), taRight);
    rightEdge -= timeW + 10;

    int dayW = 68;
    std::string fitDay = FitText(r.tmDay, dayW, Fonts().smallReg);
    pm->DrawText(cPoint(rightEdge - dayW, ry + (rh - Fonts().smallReg->Height()) / 2),
                 fitDay.c_str(), soft, bg, Fonts().smallReg, dayW, Fonts().smallReg->Height(), taRight);
    rightEdge -= dayW + 10;

    if (r.tmRecording) {
        int pw = Fonts().tinyBold->Width("Läuft") + 12;
        rightEdge -= pw;
        DrawPill(pm, rightEdge, ry + (rh - 18) / 2, 18, "Läuft",
                 ThemeColor(clrTextActive), ThemeColor(clrRecActive), bg, Fonts().tinyBold);
        rightEdge -= 6;
    }

    if (r.tmVps) {
        int pw = Fonts().tinyBold->Width("VPS") + 10;
        rightEdge -= pw;
        tColor pBg = r.current ? ThemeColor(clrTextActive) : ThemeColor(clrSurfaceAlt);
        tColor pFg = r.current ? ThemeColor(clrHighlight) : ThemeColor(clrTextSoft);
        DrawPill(pm, rightEdge, ry + (rh - 18) / 2, 18, "VPS", pFg, pBg, bg, Fonts().tinyBold);
        rightEdge -= 6;
    }

    int titleW = std::max(40, rightEdge - x);
    const cFont *tf = r.current ? Fonts().itemHeavy : (r.tmRecording ? Fonts().itemBold : Fonts().itemReg);
    std::string titleTxt = r.tmPattern ? ("{" + r.tmTitle + "}") : r.tmTitle;
    std::string fitTitle = FitText(titleTxt, titleW, tf);
    pm->DrawText(cPoint(x, ry + (rh - tf->Height()) / 2), fitTitle.c_str(), fg, bg, tf, titleW, tf->Height(), taLeft);
}

void cSkinAvgDisplayMenu::DrawRowRecording(cPixmap *pm, const RowData &r, int rx, int ry, int rw, int rh, tColor bg)
{
    tColor fg = r.current ? ThemeColor(clrTextActive) : ThemeColor(clrText);
    tColor soft = r.current ? ThemeColor(clrTextActiveSoft) : ThemeColor(clrTextSoft);
    tColor accent = r.current ? ThemeColor(clrTextActive) : ThemeColor(clrHighlight);

    if (r.recIsFolder) {
        int x = rx + 14;
        Shapes().DrawIcon(pm, IconKind::Folder, x, ry + (rh - 14) / 2, accent, bg);
        x += 24;

        int rightEdge = rx + rw - 12;
        char totBuf[24];
        snprintf(totBuf, sizeof(totBuf), "%d", r.recTotal);
        int totW = Fonts().smallBold->Width(totBuf) + 14;
        rightEdge -= totW;
        DrawPill(pm, rightEdge, ry + (rh - 20) / 2, 20, totBuf,
                 r.current ? ThemeColor(clrHighlight) : ThemeColor(clrTextMuted),
                 r.current ? ThemeColor(clrTextActive) : ThemeColor(clrSurfaceAlt),
                 bg, Fonts().smallBold);

        if (r.recNew > 0) {
            char newBuf[24];
            snprintf(newBuf, sizeof(newBuf), "%d neu", r.recNew);
            int nw = Fonts().smallBold->Width(newBuf) + 14;
            rightEdge -= nw + 6;
            DrawPill(pm, rightEdge, ry + (rh - 20) / 2, 20, newBuf,
                     r.current ? ThemeColor(clrHighlight) : ThemeColor(clrTextActive),
                     r.current ? ThemeColor(clrTextActive) : ThemeColor(clrHighlight),
                     bg, Fonts().smallBold);
        }

        int nameW = std::max(40, rightEdge - x - 10);
        const cFont *nf = r.current ? Fonts().itemHeavy : Fonts().itemBold;
        std::string fitName = FitText(r.recName, nameW, nf);
        pm->DrawText(cPoint(x, ry + (rh - nf->Height()) / 2), fitName.c_str(), fg, bg, nf, nameW, nf->Height(), taLeft);
        return;
    }

    /* Individual recording row */
    int x = rx + 12;
    int dtW = 92;
    pm->DrawText(cPoint(x, ry + (rh - Fonts().smallReg->Height()) / 2), r.recDateTime.c_str(), soft, bg,
                 Fonts().smallReg, dtW, Fonts().smallReg->Height(), taLeft);
    x += dtW + 10;

    /* Right side: duration/progress + error/marks/new/recording icons */
    int rightEdge = rx + rw - 12;
    if (!r.recDuration.empty()) {
        int dw = 60;
        if (r.recWatchPct > 0) {
            pm->DrawText(cPoint(rightEdge - dw, ry + 5), r.recDuration.c_str(), soft, bg,
                         Fonts().smallReg, dw, Fonts().smallReg->Height(), taRight);
            tColor track = r.current ? ThemeColor(clrHighlightTrack) : ThemeColor(clrBorder);
            DrawProgressBar(pm, rightEdge - dw + 6, ry + rh - 12, dw - 6, 5, r.recWatchPct, accent, track, bg);
        } else {
            pm->DrawText(cPoint(rightEdge - dw, ry + (rh - Fonts().smallReg->Height()) / 2), r.recDuration.c_str(), soft, bg,
                         Fonts().smallReg, dw, Fonts().smallReg->Height(), taRight);
        }
        rightEdge -= dw + 10;
    }

    if (r.recErrors > 0) {
        rightEdge -= 16;
        Shapes().DrawIcon(pm, IconKind::WarnError, rightEdge, ry + (rh - 14) / 2,
                          r.current ? ThemeColor(clrTextActive) : ThemeColor(clrButtonRed), bg);
        rightEdge -= 6;
    }
    if (r.recHasMarks || r.recIsEdited) {
        rightEdge -= 15;
        Shapes().DrawIcon(pm, IconKind::CutMarks, rightEdge, ry + (rh - 14) / 2, accent, bg);
        rightEdge -= 6;
    }
    if (r.recIsNew) {
        int pw = Fonts().tinyBold->Width("NEU") + 12;
        rightEdge -= pw;
        DrawPill(pm, rightEdge, ry + (rh - 18) / 2, 18, "NEU",
                 r.current ? ThemeColor(clrHighlight) : ThemeColor(clrTextActive),
                 r.current ? ThemeColor(clrTextActive) : ThemeColor(clrHighlight),
                 bg, Fonts().tinyBold);
        rightEdge -= 6;
    }
    if (r.recRecording) {
        rightEdge -= 14;
        Shapes().DrawDot(pm, rightEdge + 6, ry + rh / 2, 5, 5, ThemeColor(clrRecActive), bg);
        rightEdge -= 6;
    }

    int nameW = std::max(40, rightEdge - x);
    const cFont *nf = r.current ? Fonts().itemHeavy : Fonts().itemReg;
    std::string fitName = FitText(r.recName, nameW, nf);
    pm->DrawText(cPoint(x, ry + (rh - nf->Height()) / 2), fitName.c_str(), fg, bg, nf, nameW, nf->Height(), taLeft);
}

void cSkinAvgDisplayMenu::DrawRow(cPixmap *pm, int idx)
{
    if (idx < 0 || idx >= MAX_ROWS)
        return;
    const RowData &r = rows_[idx];
    int pw = PanelWidth();
    int rx = MARGIN_X;
    int ry = ListTop() + idx * (RowHeight() + RowGap());
    int rh = RowHeight();
    int rw = pw - 2 * MARGIN_X - (scrollTotal_ > MAX_ROWS ? 10 : 0);
    tColor panelBg = ThemeColor(clrBackgroundOSD);

    pm->DrawRectangle(cRect(rx, ry, pw - 2 * MARGIN_X, rh), panelBg);
    if (!r.valid)
        return;

    /* Main Menu matches Main.png: clean transparent unselected rows, bright lime pill on active row.
     * Full-width lists: subtle dark surface on unselected rows (cleanly separated), bright lime on active. */
    tColor rowBg = panelBg;
    if (r.current) {
        rowBg = ThemeColor(clrHighlight);
        Shapes().FillRoundedRect(pm, rx, ry, rw, rh, 7, rowBg, panelBg);
    } else if (!sidebarMode_ && !(r.kind == RowKind::Channel && r.chGroupSep)) {
        rowBg = ThemeColor(clrSurface);
        Shapes().FillRoundedRect(pm, rx, ry, rw, rh, 6, rowBg, panelBg);
    }

    switch (r.kind) {
        case RowKind::Channel:   DrawRowChannel(pm, r, rx, ry, rw, rh, rowBg); break;
        case RowKind::Event:     DrawRowEvent(pm, r, rx, ry, rw, rh, rowBg); break;
        case RowKind::Timer:     DrawRowTimer(pm, r, rx, ry, rw, rh, rowBg); break;
        case RowKind::Recording: DrawRowRecording(pm, r, rx, ry, rw, rh, rowBg); break;
        case RowKind::Generic:   DrawRowGeneric(pm, r, rx, ry, rw, rh, rowBg); break;
        case RowKind::Empty:     break;
    }
}

void cSkinAvgDisplayMenu::DrawDetailView(cPixmap *pm, bool bodyOnly)
{
    tColor bg = ThemeColor(clrBackgroundOSD);
    int cx = MARGIN_X;
    int hr = OSD_W - MARGIN_X;
    int cw = hr - cx - 14;

    if (!bodyOnly) {
        int cy = MARGIN_TOP + HEADER_H + 14;
        pm->DrawRectangle(cRect(0, cy - 4, OSD_W, FooterY() - cy + 2), bg);

        if (detailKind_ != DetailKind::Text) {
            /* Right side badges / recording dot on meta row */
            int rightX = hr;
            if (detailRecDot_ && !detailRecLabel_.empty()) {
                int lw = Fonts().smallBold->Width(detailRecLabel_.c_str());
                pm->DrawText(cPoint(rightX - lw, cy + 1), detailRecLabel_.c_str(), ThemeColor(clrText), bg,
                             Fonts().smallBold, lw, Fonts().smallBold->Height(), taRight);
                Shapes().DrawDot(pm, rightX - lw - 10, cy + 9, 5, 5, ThemeColor(clrRecActive), bg);
                rightX -= lw + 24;
            }
            if (!detailBadge2_.empty()) {
                int pw = Fonts().tinyBold->Width(detailBadge2_.c_str()) + 12;
                rightX -= pw;
                DrawPill(pm, rightX, cy, 19, detailBadge2_.c_str(), detailBadge2Fg_, detailBadge2Bg_, bg, Fonts().tinyBold);
                rightX -= 6;
            }
            if (!detailBadge1_.empty()) {
                int pw = Fonts().tinyBold->Width(detailBadge1_.c_str()) + 12;
                rightX -= pw;
                DrawPill(pm, rightX, cy, 19, detailBadge1_.c_str(), detailBadge1Fg_, detailBadge1Bg_, bg, Fonts().tinyBold);
                rightX -= 6;
            }

            if (!detailMeta_.empty()) {
                int mw = std::max(60, rightX - cx - 8);
                std::string fitMeta = FitText(detailMeta_, mw, Fonts().detailMeta);
                pm->DrawText(cPoint(cx, cy), fitMeta.c_str(), ThemeColor(clrHighlight), bg,
                             Fonts().detailMeta, mw, Fonts().detailMeta->Height(), taLeft);
                cy += Fonts().detailMeta->Height() + 6;
            }

            if (!detailTitle_.empty()) {
                cTextWrapper titleWrap(detailTitle_.c_str(), Fonts().detailTitle, cw);
                int tlh = Fonts().detailTitle->Height() + 2;
                int maxTLines = std::min(2, titleWrap.Lines());
                for (int i = 0; i < maxTLines; i++) {
                    std::string ln = titleWrap.GetLine(i) ? titleWrap.GetLine(i) : "";
                    if (i == 1 && titleWrap.Lines() > 2)
                        ln = FitText(ln + "...", cw, Fonts().detailTitle);
                    pm->DrawText(cPoint(cx, cy), ln.c_str(), ThemeColor(clrText), bg,
                                 Fonts().detailTitle, cw, tlh, taLeft);
                    cy += tlh;
                }
                cy += 2;
            }

            if (!detailSub_.empty()) {
                std::string fitSub = FitText(detailSub_, cw, Fonts().subReg);
                pm->DrawText(cPoint(cx, cy), fitSub.c_str(), ThemeColor(clrTextSoft), bg,
                             Fonts().subReg, cw, Fonts().subReg->Height(), taLeft);
                cy += Fonts().subReg->Height() + 6;
            }

            pm->DrawRectangle(cRect(cx, cy, hr - cx, 1), ThemeColor(clrBorder));
            cy += 10;
        }
        detailBodyY_ = cy;
        detailBodyH_ = std::max(40, FooterY() - 10 - cy);
    }

    const cFont *bf = fixedText_ ? Fonts().fixedBody : Fonts().detailBody;
    int lh = bf->Height() + 4;
    detailVisLines_ = std::max(1, detailBodyH_ / lh);
    int totalLines = detailBody_.Lines();
    detailTopLine_ = std::clamp(detailTopLine_, 0, std::max(0, totalLines - detailVisLines_));

    pm->DrawRectangle(cRect(0, detailBodyY_, OSD_W, detailBodyH_ + 4), bg);
    for (int i = 0; i < detailVisLines_ && detailTopLine_ + i < totalLines; i++) {
        const char *line = detailBody_.GetLine(detailTopLine_ + i);
        if (line && *line) {
            pm->DrawText(cPoint(cx, detailBodyY_ + i * lh), line, ThemeColor(clrTextMuted), bg,
                         bf, cw, lh, taLeft);
        }
    }

    if (totalLines > detailVisLines_) {
        int sbX = hr - 4;
        Shapes().FillRoundedRect(pm, sbX, detailBodyY_, 4, detailBodyH_, 2, ThemeColor(clrBorder), bg);
        int th = std::max(22, detailBodyH_ * detailVisLines_ / totalLines);
        int denom = std::max(1, totalLines - detailVisLines_);
        int ty = detailBodyY_ + (detailBodyH_ - th) * detailTopLine_ / denom;
        Shapes().FillRoundedRect(pm, sbX, ty, 4, th, 2, ThemeColor(clrHighlight), ThemeColor(clrBorder));
    }
}

void cSkinAvgDisplayMenu::RenderBitmapFallback()
{
    if (!surf_.osd) return;
    int pw = PanelWidth();
    tColor bg = ThemeColor(clrBackground);
    surf_.osd->DrawRectangle(0, 0, pw - 1, OSD_H - 1, bg);
    surf_.osd->DrawText(MARGIN_X, MARGIN_TOP, title_.c_str(), ThemeColor(clrText), bg,
                        Fonts().headTitle, pw - 110, HEADER_H, taLeft);
    surf_.osd->DrawText(pw - 96, MARGIN_TOP + 4, NowClock().c_str(), ThemeColor(clrText), bg,
                        Fonts().headClock, 78, HEADER_H, taRight);
    surf_.osd->DrawRectangle(MARGIN_X, MARGIN_TOP + HEADER_H + 4, pw - MARGIN_X, MARGIN_TOP + HEADER_H + 5, ThemeColor(clrBorder));
    if (textMode_) {
        const cFont *bf = fixedText_ ? Fonts().fixedBody : Fonts().detailBody;
        int lh = bf->Height() + 3;
        int cy = ListTop();
        for (int i = 0; i < 14 && detailTopLine_ + i < detailBody_.Lines(); i++) {
            const char *ln = detailBody_.GetLine(detailTopLine_ + i);
            if (ln)
                surf_.osd->DrawText(MARGIN_X, cy + i * lh, ln, ThemeColor(clrText), bg, bf, pw - 2 * MARGIN_X, lh, taLeft);
        }
    } else {
        for (int i = 0; i < MAX_ROWS; i++) {
            if (!rows_[i].valid) continue;
            int ry = ListTop() + i * (RowHeight() + RowGap());
            tColor rbg = rows_[i].current ? ThemeColor(clrHighlight) : ThemeColor(clrSurface);
            tColor rfg = rows_[i].current ? ThemeColor(clrTextActive) : ThemeColor(clrText);
            surf_.osd->DrawRectangle(MARGIN_X, ry, pw - MARGIN_X - 1, ry + RowHeight() - 1, rbg);
            std::string txt = rows_[i].text.empty() ? rows_[i].chName : rows_[i].text;
            surf_.osd->DrawText(MARGIN_X + 10, ry + 8, txt.c_str(), rfg, rbg, Fonts().itemReg, pw - 2 * MARGIN_X - 20, 24, taLeft);
        }
    }
}

void cSkinAvgDisplayMenu::Flush(void)
{
    if (!surf_.osd)
        return;

    int64_t t0 = NowMicros();
    std::string clk = NowClock();
    if (clk != lastClock_)
        dirtyClock_ = true;

    bool fullRedraw = dirtyFull_;
    bool anythingDirty = fullRedraw || dirtyHeader_ || dirtyClock_ || dirtyFooter_ || dirtyScroll_ || dirtyText_ || (dirtyRowMask_ != 0);
    if (!anythingDirty)
        return;

    int drawnRows = 0;

    if (surf_.trueColor && surf_.pm) {
        cPixmap *pm = surf_.pm;
        if (fullRedraw) {
            if (sidebarMode_)
                RefreshMainContext();
            DrawFrame(pm);
            DrawHeader(pm);
            if (textMode_) {
                DrawDetailView(pm, false);
            } else {
                int validCount = 0;
                for (int i = 0; i < MAX_ROWS; i++) {
                    if (rows_[i].valid) validCount++;
                    DrawRow(pm, i);
                    drawnRows++;
                }
                if (validCount == 0 && !sidebarMode_)
                    DrawEmptyState(pm);
                DrawScrollbarArea(pm);
                if (sidebarMode_)
                    DrawMainCard(pm);
            }
            DrawFooter(pm);
        } else {
            if (dirtyHeader_)
                DrawHeader(pm);
            else if (dirtyClock_)
                DrawClockOnly(pm);
            if (textMode_) {
                if (dirtyText_)
                    DrawDetailView(pm, true);
            } else {
                if (dirtyRowMask_) {
                    for (int i = 0; i < MAX_ROWS; i++) {
                        if (dirtyRowMask_ & (1u << i)) {
                            DrawRow(pm, i);
                            drawnRows++;
                        }
                    }
                }
                if (dirtyScroll_)
                    DrawScrollbarArea(pm);
            }
            if (dirtyFooter_)
                DrawFooter(pm);
        }
    } else {
        RenderBitmapFallback();
    }

    dirtyFull_ = false;
    dirtyHeader_ = false;
    dirtyClock_ = false;
    dirtyFooter_ = false;
    dirtyScroll_ = false;
    dirtyText_ = false;
    dirtyRowMask_ = 0;

    surf_.osd->Flush();
    double ms = (NowMicros() - t0) / 1000.0;
    if (fullRedraw) {
        isyslog("skinavg: Aufbauzeit %s %.2f ms", MenuCategoryName(MenuCategory()), ms);
    } else if (drawnRows > 0) {
        isyslog("skinavg: Schrittzeit %.2f ms (Zeilen=%d)", ms, drawnRows);
    }
}

} // namespace skinavg

/* SPDX-License-Identifier: GPL-2.0-only
 * Main Menu (half-width sidebar + floating info card per Main.png),
 * Full-width Menus (Channels, Schedule, Timers, Recordings, Setup, Commands),
 * Custom Item Renderers, and Scrollable Detail Views (Event, Recording, Text).
 * All drawing is deferred to Flush() with minimal 2-row redraw on cursor moves.
 */
#pragma once

#include "draw.h"

#include <vdr/skins.h>
#include <vdr/tools.h>

#include <cstdint>
#include <string>
#include <vector>

namespace skinavg {

class cSkinAvgDisplayMenu : public cSkinDisplayMenu {
    static constexpr int MAX_ROWS = 10;

    enum class RowKind {
        Empty,
        Generic,
        Channel,
        Event,
        Timer,
        Recording,
    };

    struct RowData {
        RowKind kind = RowKind::Empty;
        bool current = false;
        bool selectable = true;
        bool valid = false;

        /* Generic / Setup / Main */
        std::string text;

        /* Channel row */
        int chNumber = 0;
        std::string chName;
        std::string chProvider;
        std::string chNowTitle;
        int chNowPct = -1;
        bool chGroupSep = false;
        bool chEncrypted = false;
        bool chHevc = false;
        bool chRadio = false;
        bool chLive = false;

        /* Event row */
        int evChNum = 0;
        std::string evChName;
        std::string evDate;
        std::string evTime;
        std::string evEndTime;
        std::string evTitle;
        std::string evShort;
        int evPct = -1;
        eTimerMatch evTimerMatch = tmNone;
        bool evTimerActive = false;
        bool evTimerRecording = false;
        bool evVps = false;
        bool evWithChannel = false;
        bool evWithDate = false;

        /* Timer row */
        int tmChNum = 0;
        std::string tmChName;
        std::string tmDay;
        std::string tmTimeRange;
        std::string tmTitle;
        bool tmActive = false;
        bool tmRecording = false;
        bool tmVps = false;
        bool tmPattern = false;
        bool tmFirstDay = false;

        /* Recording row */
        bool recIsFolder = false;
        int recTotal = 0;
        int recNew = 0;
        std::string recDateTime;
        std::string recName;
        std::string recDuration;
        int recWatchPct = -1;
        bool recIsNew = false;
        bool recHasMarks = false;
        bool recIsEdited = false;
        bool recRecording = false;
        int recErrors = 0;
    };

    Surface surf_;
    bool sidebarMode_ = false;
    bool textMode_ = false;
    bool fixedText_ = false;

    std::string title_;
    std::string btn_[4];
    std::string message_;
    eMessageType msgType_ = mtInfo;
    eMenuSortMode sortMode_ = msmUnknown;

    int scrollTotal_ = 0;
    int scrollOffset_ = 0;

    std::vector<RowData> rows_;

    /* Detail view state (Event, Recording, Text) */
    enum class DetailKind { None, Event, Recording, Text };
    DetailKind detailKind_ = DetailKind::None;
    std::string detailMeta_;
    std::string detailTitle_;
    std::string detailSub_;
    std::string detailBadge1_;
    tColor detailBadge1Bg_ = 0;
    tColor detailBadge1Fg_ = 0;
    std::string detailBadge2_;
    tColor detailBadge2Bg_ = 0;
    tColor detailBadge2Fg_ = 0;
    bool detailRecDot_ = false;
    std::string detailRecLabel_;
    std::string detailRawBody_;
    cTextWrapper detailBody_;
    int detailTopLine_ = 0;
    int detailVisLines_ = 1;
    int detailBodyY_ = 0;
    int detailBodyH_ = 0;

    /* Deferred dirty tracking */
    bool dirtyFull_ = true;
    bool dirtyHeader_ = true;
    bool dirtyClock_ = false;
    bool dirtyFooter_ = true;
    bool dirtyScroll_ = true;
    bool dirtyText_ = false;
    uint32_t dirtyRowMask_ = 0;
    std::string lastClock_;

    /* Cached contextual data for Main Menu (updated safely in Flush) */
    std::string mainLiveChan_;
    int mainActiveTimers_ = 0;
    int mainRecTimers_ = 0;
    int mainRecTotal_ = 0;
    int mainRecNew_ = 0;
    bool mainCardValid_ = false;
    bool mainCardIsRec_ = false;
    std::string mainCardKicker_;
    std::string mainCardTitle_;
    std::string mainCardBody_;

    int PanelWidth() const { return sidebarMode_ ? 376 : OSD_W; }
    int ListTop() const { return sidebarMode_ ? 64 : 60; }
    int RowHeight() const { return sidebarMode_ ? 40 : 42; }
    int RowGap() const { return sidebarMode_ ? 4 : 4; }
    int FooterY() const { return OSD_H - MARGIN_BOTTOM - FOOTER_H; }
    bool IsSetupOrEditMenu() const;
    int ComputeTabCol1(int availW);
    void UpdateEditableWidth();
    void RefreshMainContext();

    struct ButtonSlot {
        int x = 0;
        int availW = 0;
        bool visible = false;
    };
    const cFont *LayoutButtons(int x0, int w, ButtonSlot out[4]) const;

    void DrawFrame(cPixmap *pm);
    void DrawHeader(cPixmap *pm);
    void DrawClockOnly(cPixmap *pm);
    void DrawFooter(cPixmap *pm);
    void DrawScrollbarArea(cPixmap *pm);
    void DrawMainCard(cPixmap *pm);
    void DrawEmptyState(cPixmap *pm);
    void DrawRow(cPixmap *pm, int idx);
    void DrawRowGeneric(cPixmap *pm, const RowData &r, int rx, int ry, int rw, int rh, tColor bg);
    void DrawRowChannel(cPixmap *pm, const RowData &r, int rx, int ry, int rw, int rh, tColor bg);
    void DrawRowEvent(cPixmap *pm, const RowData &r, int rx, int ry, int rw, int rh, tColor bg);
    void DrawRowTimer(cPixmap *pm, const RowData &r, int rx, int ry, int rw, int rh, tColor bg);
    void DrawRowRecording(cPixmap *pm, const RowData &r, int rx, int ry, int rw, int rh, tColor bg);
    void DrawDetailView(cPixmap *pm, bool bodyOnly);
    void RenderBitmapFallback();

public:
    cSkinAvgDisplayMenu();
    ~cSkinAvgDisplayMenu() override = default;

    void SetMenuCategory(eMenuCategory MenuCategory) override;
    void SetMenuSortMode(eMenuSortMode MenuSortMode) override;
    void SetTabs(int Tab1, int Tab2 = 0, int Tab3 = 0, int Tab4 = 0, int Tab5 = 0) override;
    int MaxItems(void) override { return MAX_ROWS; }
    void Clear(void) override;
    void SetTitle(const char *Title) override;
    void SetButtons(const char *Red, const char *Green = nullptr, const char *Yellow = nullptr, const char *Blue = nullptr) override;
    void SetMessage(eMessageType Type, const char *Text) override;

    void SetItem(const char *Text, int Index, bool Current, bool Selectable) override;
    bool SetItemChannel(const cChannel *Channel, int Index, bool Current, bool Selectable, bool WithProvider) override;
    bool SetItemEvent(const cEvent *Event, int Index, bool Current, bool Selectable, const cChannel *Channel, bool WithDate, eTimerMatch TimerMatch, const cTimer *Timer) override;
    bool SetItemEvent(const cEvent *Event, int Index, bool Current, bool Selectable, const cChannel *Channel, bool WithDate, eTimerMatch TimerMatch, bool TimerActive) override;
    bool SetItemTimer(const cTimer *Timer, int Index, bool Current, bool Selectable) override;
    bool SetItemRecording(const cRecording *Recording, int Index, bool Current, bool Selectable, int Level, int Total, int New) override;

    void SetScrollbar(int Total, int Offset) override;
    void SetEvent(const cEvent *Event) override;
    void SetRecording(const cRecording *Recording) override;
    void SetText(const char *Text, bool FixedFont) override;
    void Scroll(bool Up, bool Page) override;
    int GetTextAreaWidth(void) const override;
    const cFont *GetTextAreaFont(bool FixedFont) const override;
    void Flush(void) override;
};

} // namespace skinavg

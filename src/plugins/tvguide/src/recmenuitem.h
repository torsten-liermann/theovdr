#ifndef __TVGUIDE_RECMENUITEM_H
#define __TVGUIDE_RECMENUITEM_H

#define AUTO_ADVANCE_TIMEOUT 1500

#include <string>
#include <vdr/keys.h>
#include <vdr/tools.h> 
#include "config.h"
#include "styledpixmap.h"
#include "timerconflict.h"
#include "searchtimer.h"

enum eRecMenuState {
    rmsConsumed,
    rmsNotConsumed,
    rmsRefresh,
    rmsContinue,
    rmsClose,
    rmsDisabled,
    //INSTANT TIMER
    rmsInstantRecord,
    rmsInstantRecordFolder,
    rmsIgnoreTimerConflict,
    rmsDeleteTimerConflictMenu,
    rmsEditTimerConflictMenu,
    rmsSearchRerunsTimerConflictMenu,
    rmsSaveTimerConflictMenu,
    rmsTimerConflictShowInfo,
    rmsOnOffTimer,
    rmsDeleteTimer,
    rmsDeleteTimerConfirmation,
    rmsEditTimer,
    rmsSaveTimer,
    //SEARCH
    rmsSearch,
    rmsSearchWithOptions,
    rmsSearchPerform,
    rmsSearchShowInfo,
    rmsSearchRecord,
    rmsSearchDeleteTimer,
    rmsSearchRecordConfirm,
    rmsSearchNothingFoundConfirm,
    //SERIES TIMER
    rmsSeriesTimer,
    rmsSeriesTimerFolder,
    rmsSeriesTimerCreate,
    //SEARCHTIMER
    rmsSearchTimer,
    rmsSearchTimerOptions,
    rmsSearchTimers,
    rmsSearchTimerEdit,
    rmsSearchTimerEditUpdate,
    rmsSearchTimerTest,
    rmsSearchTimerSave,
    rmsSearchTimerCreateWithTemplate,
    rmsSearchTimerDeleteConfirm,
    rmsSearchTimerDelete,
    rmsSearchTimerDeleteWithTimers,
    rmsSearchTimerRecord,
    //SWITCHTIMER
    rmsSwitchTimer,
    rmsSwitchTimerCreate,
    rmsSwitchTimerDelete,
    //RECORDINGS SEARCH
    rmsRecordingSearch,
    rmsRecordingSearchResult,
    rmsRecordingSearchShowInfo,
    rmsRecordingDelete,
    rmsRecordingDeleteConfirmation,
    //TIMER CONFLICTS
    rmsTimerConflict,
    rmsTimerConflicts,
    rmsTimerConflictIgnoreReruns,
    rmsTimerConflictRecordRerun,
    //TIMELINE
    rmsTimeline,
    rmsTimelineTimerShowInfo,
    rmsTimelineTimerEdit,
    rmsTimelineTimerSave,
    rmsTimelineTimerDelete,
    //FAVORITES
    rmsFavoritesRecord,
    rmsFavoritesRecordConfirm,
    rmsFavoritesNow,
    rmsFavoritesNext,    
    rmsFavoritesUser1,
    rmsFavoritesUser2,
    rmsFavoritesUser3,
    rmsFavoritesUser4,
};

enum eDependend {
    eGreater,
    eLower,
};

// --- cRecMenuItem  -------------------------------------------------------------
class cRecMenuItem : public cListObject, public cStyledPixmap {
protected:
    int x, y;
    int width, height;
    bool selectable;
    bool active;
    bool defaultBackground;
    bool drawn;
    eRecMenuState action;
    tColor colorText;
    tColor colorTextBack;
    const cFont *font = nullptr;
    const cFont *fontSmall = nullptr;
    const cFont *fontLarge = nullptr;
    cPixmap *pixmapVal = nullptr;
public:
    cRecMenuItem(void);
    ~cRecMenuItem(void);
    void SetGeometry(int x, int y, int width);
    virtual void SetPixmaps(void);
    int GetHeight(void) { return height; };
    virtual int GetWidth(void) { return 0; };
    virtual void CalculateHeight(int textWidth) {};
    virtual void SetActive(void) { this->active = true; }
    virtual void SetInactive(void) { this->active = false; }
    bool IsSelectable(void) { return selectable; }
    bool IsActive(void) { return active; }
    virtual void SetBackground(void);
    virtual void Draw(void) {};
    virtual void Hide(void);
    virtual void Show(void);
    virtual int GetIntValue(void) { return -1; };
    virtual time_t GetTimeValue(void) { return 0; };
    virtual bool GetBoolValue(void) { return false; };
    virtual cString GetStringValue(void) { return cString(""); };
    virtual const cEvent *GetEvent(void) { return nullptr; };
    virtual const cRecording *GetRecording(void) { return nullptr; };
    virtual eRecMenuState ProcessKey(eKeys Key) { return rmsNotConsumed; };
};

// --- cRecMenuItemButton  -------------------------------------------------------
class cRecMenuItemButton : public cRecMenuItem {
private:
    cString text;
    bool halfWidth;
    bool alignLeft;
    const cFont *fontButtons = nullptr;
    cPixmap *pixmapText;
public:
    cRecMenuItemButton(const char *text, eRecMenuState action, bool active, bool halfWidth = false, bool alignLeft = false, bool largeFont = false);
    ~cRecMenuItemButton(void);
    int GetWidth(void) override;
    void SetPixmaps(void) override;
    void Draw(void) override;
    void Hide(void) override;
    void Show(void) override;
    cString GetStringValue(void) override { return text; };
    eRecMenuState ProcessKey(eKeys Key) override;
};

// --- cRecMenuItemButtonYesNo  -------------------------------------------------------
class cRecMenuItemButtonYesNo : public cRecMenuItem {
private:
    cString textYes;
    cString textNo;
    eRecMenuState actionNo;
    bool yesActive;
    cStyledPixmap *pixmapNo;
    tColor colorTextNo;
    tColor colorTextNoBack;
public:
    cRecMenuItemButtonYesNo(cString textYes,
                            cString textNo,
                            eRecMenuState actionYes, 
                            eRecMenuState actionNo,
                            bool active);
    ~cRecMenuItemButtonYesNo(void);
    void SetPixmaps(void) override;
    void SetBackground(void) override;
    void Hide(void) override;
    void Show(void) override;
    void Draw(void) override;
    eRecMenuState ProcessKey(eKeys Key) override;
};

// --- cRecMenuItemInfo  -------------------------------------------------------
class cRecMenuItemInfo : public cRecMenuItem {
private:
    int numLines;
    cString text;
    std::string line1;
    std::string line2;
    std::string line3;
    std::string line4;
    cTextWrapper wrapper;
    int border;
    const cFont *fontInfo;
public:
    cRecMenuItemInfo(const char *text, bool largeFont = false);
    cRecMenuItemInfo(std::string line1, int numLines = 1, std::string line2 = "", std::string line3 = "", std::string line4 = "", int width = 80, bool largeFont = false);
    ~cRecMenuItemInfo(void);
    void SetBackground(void) override;
    void CalculateHeight(int textWidth) override;
    void Draw(void) override;
};

// --- cRecMenuItemInt  -------------------------------------------------------
class cRecMenuItemInt : public cRecMenuItem {
private:
    cString text;
    int currentVal;
    int *callback;
    int minVal;
    int maxVal;
    bool fresh;
    void DrawValue(void);
public:
    cRecMenuItemInt(cString text,
                    int minVal,
                    int maxVal,
                    bool active = false,
                    int *callback = nullptr,
                    eRecMenuState action = rmsNotConsumed);
    ~cRecMenuItemInt(void);
    void SetPixmaps(void) override;
    void SetBackground(void) override;
    eRecMenuState ProcessKey(eKeys Key) override;
    void Draw(void) override;
    int GetIntValue(void) override { return currentVal; };
};

// --- cRecMenuItemBool  -------------------------------------------------------
class cRecMenuItemBool : public cRecMenuItem {
private:
    cString text;
    bool yes;
    bool *callback;
    bool refresh;
    void DrawValue(void);
public:
    cRecMenuItemBool(cString text,
                     bool active = false,
                     bool *callback = nullptr,
                     eRecMenuState action = rmsNotConsumed,
                     bool refresh = false);
    cRecMenuItemBool(cString text,
                     bool active = false,
                     int *callback = nullptr,
                     eRecMenuState action = rmsNotConsumed,
                     bool refresh = false);
    ~cRecMenuItemBool(void);
    void SetPixmaps(void) override;
    eRecMenuState ProcessKey(eKeys Key) override;
    void Draw(void) override;
    bool GetBoolValue(void) override { return yes; };
};

// --- cRecMenuItemSelect  -------------------------------------------------------
class cRecMenuItemSelect : public cRecMenuItem {
private:
    cString text;
    int currentVal;
    int *callback;
    bool refresh;
    std::vector<std::string> strings;
    int numValues;
    void DrawValue(void);
public:
    cRecMenuItemSelect(cString text,
                       std::vector<std::string> Strings,
                       bool active = false,
                       int *callback = nullptr,
                       eRecMenuState action = rmsNotConsumed,
                       bool refresh = false);
    ~cRecMenuItemSelect(void);
    void SetPixmaps(void) override;
    eRecMenuState ProcessKey(eKeys Key) override;
    void Draw(void) override;
    int GetIntValue(void) override { return currentVal; };
    cString GetStringValue(void) override { return strings[currentVal].c_str(); };
};

// --- cRecMenuItemSelectDirectory  -------------------------------------------------------
class cRecMenuItemSelectDirectory : public cRecMenuItem {
private:
    cString text;
    std::string originalFolder;
    std::vector<std::string> folders;
    int currentVal;
    char *callback;
    int numValues;
    void DrawValue(void);
    int GetInitial(void);
    void SetCallback(void);
public:
    cRecMenuItemSelectDirectory(cString text,
                                std::string originalFolder,
                                bool active = false,
                                char *callback = nullptr,
                                eRecMenuState action = rmsNotConsumed,
                                bool isSearchTimer = false);
    ~cRecMenuItemSelectDirectory(void);
    void SetPixmaps(void) override;
    eRecMenuState ProcessKey(eKeys Key) override;
    void Draw(void) override;
};

// --- cRecMenuItemText  -------------------------------------------------------
class cRecMenuItemText : public cRecMenuItem {
private:
    cString title;
    char *value;
    char *callback;
    int length;
    const char *allowed;
    int pos, offset;
    bool insert, newchar, uppercase;
    int lengthUtf8;
    uint *valueUtf8;
    uint *allowedUtf8;
    uint *charMapUtf8;
    uint *currentCharUtf8;
    eKeys lastKey;
    cTimeMs autoAdvanceTimeout;
    cStyledPixmap *pixmapKeyboard;
    cPixmap *pixmapKeyboardHighlight;
    cPixmap *pixmapKeyboardIcons;
    int keyboardWidth;
    int gridWidth;
    int gridHeight;
    int keyboardHeight;
    bool keyboardDrawn;
    uint *IsAllowed(uint c);
    void AdvancePos(void);
    uint Inc(uint c, bool Up);
    void Type(uint c);
    void Insert(void);
    void Delete(void);
    void EnterEditMode(void);
    void LeaveEditMode(bool SaveValue = false);
    void SetText(void);
    void ActivateKeyboard(void);
    void DeactivateKeyboard(void);
    void HighlightSMSKey(int num);
    void ClearSMSKey(void);
    char *GetSMSKeys(int num);
    void DrawValue(char *newValue);
public:
    cRecMenuItemText(cString title,
                     int length,
                     bool active = false,
                     char *callback = nullptr);
    ~cRecMenuItemText(void);
    void SetPixmaps(void) override;
    void Hide(void) override;
    void Show(void) override;
    void Draw(void) override;
    void SetBackground(void) override;
    eRecMenuState ProcessKey(eKeys Key) override;
    cString GetStringValue(void) override { return value; };
    bool InEditMode(void) { return valueUtf8 != nullptr; };
};


// --- cRecMenuItemTime  -------------------------------------------------------
class cRecMenuItemTime : public cRecMenuItem {
private:
    cString text;
    int value;
    int *callback;
    int mm;
    int hh;
    int pos;
    bool fresh;
    void DrawValue(void);
public:
    cRecMenuItemTime(cString text,
                    bool active = false,
                    int *callback = nullptr,
                    eRecMenuState action = rmsNotConsumed);
    ~cRecMenuItemTime(void);
    void SetPixmaps(void) override;
    eRecMenuState ProcessKey(eKeys Key) override;
    void Draw(void) override;
    int GetIntValue(void)  override { return value; };
};

// --- cRecMenuItemDay  -------------------------------------------------------
class cRecMenuItemDay : public cRecMenuItem {
private:
    cString text;
    time_t currentVal;
    time_t *callback;
    void DrawValue(void);
public:
    cRecMenuItemDay(cString text,
                    bool active = false,
                    time_t *callback = nullptr,
                    eRecMenuState action = rmsNotConsumed);
    ~cRecMenuItemDay(void);
    void SetPixmaps(void) override;
    eRecMenuState ProcessKey(eKeys Key) override;
    void Draw(void) override;
    time_t GetTimeValue(void) override { return currentVal; };
};

// --- cRecMenuItemTimer  -------------------------------------------------------
class cRecMenuItemTimer : public cRecMenuItem {
private:
    const cTimer *timer;
    eRecMenuState action2;
    eRecMenuState action3;
    eRecMenuState action4;
    int iconActive;
    cPixmap *pixmapIcons;
    time_t conflictStart;
    time_t conflictStop;
    time_t overlapStart;
    time_t overlapStop;
    int DrawIcons(void);
    void DrawTimerConflict(void);
public:
    cRecMenuItemTimer(const cTimer *timer, 
                      eRecMenuState action1, 
                      eRecMenuState action2,
                      eRecMenuState action3,
                      eRecMenuState action4,
                      time_t conflictStart,
                      time_t conflictStop,
                      time_t overlapStart,
                      time_t overlapStop,
                      bool active);
    ~cRecMenuItemTimer(void);
    void SetPixmaps(void) override;
    void Hide(void) override;
    void Show(void) override;
    void Draw(void) override;
    eRecMenuState ProcessKey(eKeys Key) override;
};

// --- cRecMenuItemTimerConflictHeader -------------------------------------------------------

class cRecMenuItemTimerConflictHeader: public cRecMenuItem {
private:
    time_t conflictStart;
    time_t conflictStop;
    time_t overlapStart;
    time_t overlapStop;
public:
    cRecMenuItemTimerConflictHeader(time_t conflictStart,
                                    time_t conflictStop,
                                    time_t overlapStart,
                                    time_t overlapStop);
    ~cRecMenuItemTimerConflictHeader(void);
    void SetPixmaps(void) override;
    void SetBackground(void) override;
    void Draw(void) override;
};

// --- cRecMenuItemEvent  -------------------------------------------------------
class cRecMenuItemEvent : public cRecMenuItem {
private:
    const cEvent *event;
//    const cChannel *channel = nullptr;
    eRecMenuState action2;
    int iconActive;
    cPixmap *pixmapText;
    cPixmap *pixmapIcons;
    bool HasTimer(void);
    int DrawIcons(void);
public:
    cRecMenuItemEvent(const cEvent *event, 
                      eRecMenuState action1, 
                      eRecMenuState action2, 
                      bool active);
    ~cRecMenuItemEvent(void);
    void SetPixmaps(void) override;
    void Hide(void) override;
    void Show(void) override;
    void Draw(void) override;
    const cEvent *GetEvent(void) override { return event; };
    eRecMenuState ProcessKey(eKeys Key) override;
};

// --- cRecMenuItemChannelChooser -------------------------------------------------------
class cRecMenuItemChannelChooser : public cRecMenuItem {
private:
    cString text;
    const cChannel *chanNew;
    const cChannel *channel;
    int channelNumber;
    int *callback;
    bool initialChannelSet;
    bool fresh;
    void DrawValue(void);
public:
    cRecMenuItemChannelChooser (cString text,
                                bool active = false,
                                int *callback = nullptr,
                                eRecMenuState action = rmsNotConsumed);
    ~cRecMenuItemChannelChooser(void);
    void SetPixmaps(void) override;
    eRecMenuState ProcessKey(eKeys Key) override;
    void Draw(void) override;
    int GetIntValue(void) override;
};

// --- cRecMenuItemDayChooser -------------------------------------------------------
class cRecMenuItemDayChooser : public cRecMenuItem {
private:
    cString text;
    int weekdays;
    int *callback;
    bool epgsearchMode;
    std::string days;
    int daysX;
    int daysY;
    int daysSize;
    int selectedDay;
    cPixmap *pixmapWeekdays;
    cPixmap *pixmapWeekdaysSelect;
    void SetSizes(void);
    void DrawDays(void);
    void DrawHighlight(int day);
    void ToggleDay(void);
    bool WeekDaySet(unsigned day);
public:
    cRecMenuItemDayChooser (cString text,
                            bool active = false,
                            int *callback = nullptr);
    ~cRecMenuItemDayChooser(void);
    void SetPixmaps(void) override;
    void Hide(void) override;
    void Show(void) override;
    void Draw(void) override;
    void SetBackground(void) override;
    eRecMenuState ProcessKey(eKeys Key) override;
    int GetIntValue(void) override { return weekdays;} ;
};

// --- cRecMenuItemRecording  -------------------------------------------------------
class cRecMenuItemRecording : public cRecMenuItem {
private:
    const cRecording *recording;
    cPixmap *pixmapText;
public:
    cRecMenuItemRecording(const cRecording *recording, bool active);
    ~cRecMenuItemRecording(void);
    eRecMenuState ProcessKey(eKeys Key) override;
    void SetPixmaps(void) override;
    void Hide(void) override;
    void Show(void) override;
    void Draw(void) override;
    const cRecording *GetRecording(void) override { return recording; };
};

// --- cRecMenuItemTimelineHeader  -------------------------------------------------------
class cRecMenuItemTimelineHeader : public cRecMenuItem {
private:
    time_t day;
    const cTimer *timer = nullptr;
    std::vector<cTVGuideTimerConflict*> conflicts;
    cPixmap *pixmapTimeline;
    cPixmap *pixmapTimerInfo;
    cPixmap *pixmapTimerConflicts;
    float width5Mins;
    int x0;
    int numTimersToday = 0;
    bool timelineDrawn;
    void DrawTimeline(void);
    void DrawTimerConflicts(void);
    void DrawCurrentTimer(void);
public:
    cRecMenuItemTimelineHeader(time_t day, std::vector<cTVGuideTimerConflict*> conflictsToday);
    ~cRecMenuItemTimelineHeader(void);
    void SetDay(time_t day) { this->day = day; };
    void SetPixmaps(void) override;
    void SetCurrentTimer(const cTimer *timer) { this->timer = timer; };
    void UnsetCurrentTimer(void) { timer = nullptr; };
    void SetNumTimersToday(int numTimersToday) { this->numTimersToday = numTimersToday; };
    void RefreshTimerDisplay(void);
    void Hide(void) override;
    void Show(void) override;
    void Draw(void) override;
};

// --- cRecMenuItemTimelineTimer  -------------------------------------------------------
class cRecMenuItemTimelineTimer : public cRecMenuItem {
private:
    const cTimer *timer;
    std::vector<cTVGuideTimerConflict*> conflicts;
    cPixmap *pixmapBack;
    cPixmap *pixmapTimerConflicts;
    cRecMenuItemTimelineHeader *header;
    int x0;
    float width5Mins;
    time_t start;
    time_t stop;
    void DrawBackground(void);
    void DrawTimerBar(void);
    void DrawTimeScale(void);
    void DrawTimerConflicts(void);
    void DrawNoTimerInfo(void);
public:
    cRecMenuItemTimelineTimer(const cTimer *timer, time_t start, time_t stop, std::vector<cTVGuideTimerConflict*> conflictsToday, cRecMenuItemTimelineHeader *header, bool active);
    ~cRecMenuItemTimelineTimer(void);
    void SetActive(void) override;
    void SetInactive(void) override;
    void SetPixmaps(void) override;
    void Hide(void) override;
    void Show(void) override;
    void Draw(void) override;
    const cTimer *GetTimer(void);
    eRecMenuState ProcessKey(eKeys Key) override;
};

// --- cRecMenuItemSearchTimer  -------------------------------------------------------
class cRecMenuItemSearchTimer : public cRecMenuItem {
private:
    cTVGuideSearchTimer timer;
    eRecMenuState action1;
    eRecMenuState action2;
    eRecMenuState action3;
    int iconActive;
    cPixmap *pixmapText;
    cPixmap *pixmapIcons;
    int DrawIcons(void);
public:
    cRecMenuItemSearchTimer(cTVGuideSearchTimer timer, 
                            eRecMenuState action1,
                            eRecMenuState action2,
                            eRecMenuState action3,
                            bool active);
    ~cRecMenuItemSearchTimer(void);
    void SetPixmaps(void) override;
    void Hide(void) override;
    void Show(void) override;
    void Draw(void) override;
    cTVGuideSearchTimer GetTimer(void) { return timer; };
    eRecMenuState ProcessKey(eKeys Key) override;
};

// --- cRecMenuItemFavorite  -------------------------------------------------------
class cRecMenuItemFavorite : public cRecMenuItem {
private:
    cTVGuideSearchTimer favorite;
    eRecMenuState action1;
    cPixmap *pixmapText;
    cPixmap *pixmapIcons;
    int DrawIcons(void);
public:
    cRecMenuItemFavorite(cTVGuideSearchTimer favorite, 
                         eRecMenuState action1,
                         bool active);
    ~cRecMenuItemFavorite(void);
    void SetPixmaps(void) override;
    void Hide(void) override;
    void Show(void) override;
    void Draw(void) override;
    cTVGuideSearchTimer GetFavorite(void) { return favorite; };
    eRecMenuState ProcessKey(eKeys Key) override;
};

// --- cRecMenuItemFavoriteStatic  -------------------------------------------------------
class cRecMenuItemFavoriteStatic : public cRecMenuItem {
private:
    std::string text;
    cPixmap *pixmapText;
    cPixmap *pixmapIcons;
    int DrawIcons(void);
public:
    cRecMenuItemFavoriteStatic(std::string text, eRecMenuState action, bool active);
    ~cRecMenuItemFavoriteStatic(void);
    void SetPixmaps(void) override;
    void Hide(void) override;
    void Show(void) override;
    void Draw(void) override;
    eRecMenuState ProcessKey(eKeys Key) override;
};

#endif //__TVGUIDE_RECMENUITEM_H

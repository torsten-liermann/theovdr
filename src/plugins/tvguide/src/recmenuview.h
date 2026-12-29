#ifndef __TVGUIDE_RECMENUVIEW_H
#define __TVGUIDE_RECMENUVIEW_H

#include "recmenu.h"
#include "recmanager.h"
#include "services/epgsearch.h"

// --- cRecMenuView  -------------------------------------------------------------
class cRecMenuView {
private:
    bool active = false;
    cRecMenu *activeMenu = nullptr;
    cRecMenu *activeMenuBuffer = nullptr;
    cRecMenu *activeMenuBuffer2 = nullptr;
    const cEvent *event = nullptr;
    const cEvent *displayEvent = nullptr;
    const cRecording *displayRecording = nullptr;
    std::string searchString = "";
    cRecManager *recManager = nullptr;
    cTVGuideTimerConflicts *timerConflicts = nullptr;
    cDetailView *detailView = nullptr;
    cPixmap *pixmapBackground = nullptr;
    void SetBackground(void);
    void DeleteBackground(void);
    void DisplaySearchTimerList(void);
    bool DisplayTimerConflict(const cTimer *timer);
    bool DisplayTimerConflict(int timerID);
    void DisplayDetailedView(const cEvent *ev = nullptr, const cRecording *rec = NULL);
    void DisplayFavoriteResults(std::string header, const cEvent **result, int numResults);
    eOSState StateMachine(eRecMenuState nextState);
public:
    cRecMenuView(void);
    virtual ~cRecMenuView(void);
    bool IsActive(void) { return active; };
    void Start(const cEvent *event);
    void DisplayFavorites(void);
    void Close(void);
    void Hide(bool full = false);
    void Activate(bool full = false);
    const cEvent *GetEvent(void) { return displayEvent; };
    const cRecording *GetRecording(void) { return displayRecording; };
    eOSState ProcessKey(eKeys Key);
};

#endif //__TVGUIDE_RECMENUVIEW_H

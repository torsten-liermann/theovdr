#ifndef __TVGUIDE_VIEW_H
#define __TVGUIDE_VIEW_H

#include <vector>
#include <string>
#include <sstream>
#include <vdr/skins.h>
#include "services/scraper2vdr.h"
#include "services/epgsearch.h"
#include "services/remotetimers.h"
#include "config.h"
#include "imagecache.h"
#include "imageloader.h"
#include "tools.h"

enum eEPGViewTabs {
    evtInfo = 0,
    evtAddInfo,
    evtImages,
    evtCount
};

enum eMediaViewTabs {
    mvtInfo = 0,
    mvtAddInfo,
    mvtCast,
    mvtOnlineInfo,
    mvtImages,
    mvtCount
};

class cView : public cThread {
protected:
    const cEvent *event;
    cPixmap *pixmapBackground = nullptr;
    cStyledPixmap *pixmapHeader = nullptr;
    cPixmap *pixmapHeaderLogo = nullptr;
    cPixmap *pixmapContent = nullptr;
    cPixmap *pixmapPoster = nullptr;
    cPixmap *pixmapScrollbar = nullptr;
    cPixmap *pixmapScrollbarBack = nullptr;
    cPixmap *pixmapTabs = nullptr;
    cFont *font, *fontSmall, *fontHeader, *fontHeaderLarge;
    int activeView;
    bool scrollable;
    bool tabbed;
    int x, y;
    int width, height;
    int border;
    int headerWidth, headerHeight;
    int contentHeight;
    int tabHeight;
    int scrollbarWidth;
    cTextWrapper wrapper;
    std::vector<std::string> tabs;
    std::string title;
    std::string subTitle;
    std::string dateTime;
    std::string infoText;
    std::string addInfoText;
    const cChannel *channel;
    int eventID;
    bool headerDrawn;
    void DrawHeader(void);
    void ClearContent(void);
    void CreateContent(int fullHeight);
    void DrawContent(std::string *text, cTvMedia *img = nullptr);
    void DrawFloatingContent(std::string *infoText, cTvMedia *img = nullptr, cTvMedia *img2 = nullptr);
    void CreateFloatingTextWrapper(cTextWrapper *twNarrow, cTextWrapper *twFull, std::string *text, int widthImg, int heightImg);
    void DrawActors(std::vector<cActor> *actors);
    void ClearScrollbar(void);
    cImage *CreateScrollbarImage(int width, int height, tColor clrBgr, tColor clrBlend);
    virtual void SetTabs(void) {};
    void DrawTabs(void);
public:    
    cView(void);
    ~cView(void);
    void SetTitle(const char *t) { title = t ? t : ""; };
    void SetSubTitle(const char *s) { subTitle = s ? s : ""; };
    void SetDateTime(const char *dt) { dateTime = dt; };
    void SetInfoText(const char *i) { infoText = i ? i : ""; };
    void SetAdditionalInfoText(std::string addInfo) { addInfoText = addInfo; };
    void SetChannel(const cChannel *c) { channel = c; };
    void SetEventID(int id) { eventID = id; };
    void SetEvent(const cEvent *event) { this->event = event; };
    virtual void LoadMedia(void) {};
    void SetGeometry(void);
    void SetFonts(void);
    bool KeyUp(void);
    bool KeyDown(void);
    virtual void KeyLeft(void) {};
    virtual void KeyRight(void) {};
    void DrawScrollbar(void);
    virtual void Action(void) {};
};

class cEPGView : public cView {
protected:
    std::vector<std::string> epgPics;
    int numEPGPics;
    int numTabs;
    void SetTabs(void) override;
    void CheckEPGImages(void);
    void DrawImages(void);
public:    
    cEPGView(void);
    ~cEPGView(void);
    void KeyLeft(void) override;
    void KeyRight(void) override;
    void Action(void) override;
};

class cSeriesView : public cView {
protected:
    int seriesId;
    int episodeId;
    cSeries series;
    std::string tvdbInfo;
    void SetTabs(void) override;
    void CreateTVDBInfo(void);
    void DrawImages(void);
    int GetRandomPoster(void);
public:    
    cSeriesView(int seriesId, int episodeId);
    ~cSeriesView(void);
    void LoadMedia(void) override;
    void KeyLeft(void) override;
    void KeyRight(void) override;
    void Action(void) override;
};

class cMovieView : public cView {
protected:
    int movieId;
    cMovie movie;
    std::string movieDBInfo;
    void SetTabs(void) override;
    void CreateMovieDBInfo(void);
    void DrawImages(void);
public:    
    cMovieView(int movieId);
    ~cMovieView(void);
    void LoadMedia(void) override;
    void KeyLeft(void) override;
    void KeyRight(void) override;
    void Action(void) override;
};

#endif //__TVGUIDE_VIEW_H

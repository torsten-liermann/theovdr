#ifndef __TVGUIDE_TIMELINE_H
#define __TVGUIDE_TIMELINE_H

#include "timemanager.h"
#include "styledpixmap.h"

// --- cTimeLine  -------------------------------------------------------------

class cTimeLine {
private:
    cStyledPixmap *dateViewer = nullptr;
    cPixmap *timeline = nullptr;
    cStyledPixmap *clock = nullptr;
    cPixmap *timeBase = nullptr;
    cString lastClock;
    void DecorateTile(int posX, int posY, int tileWidth, int tileHeight);
    void DrawRoundedCorners(int posX, int posY, int width, int height, int radius);
    cImage *CreateBackgroundImage(int width, int height, tColor clrBgr, tColor clrBlend);
    void DrawDateViewer(void);
    void DrawTimeline(void);
public:
    cTimeLine(void);
    ~cTimeLine(void);
    void Draw(void);
    void DrawTimeIndicator(void);
    bool DrawClock(void);
};

#endif //__TVGUIDE_TIMELINE_H

#ifndef __TVGUIDE_STATUSHEADER_H
#define __TVGUIDE_STATUSHEADER_H

#include "styledpixmap.h"
#include "gridelement.h"

// --- cStatusHeader  -------------------------------------------------------------

class cStatusHeader : public cStyledPixmap {
private:
    int width, height;
    int tvFrameWidth;
    cPixmap *pixmapText;
    cPixmap *pixmapTVFrame;
    int DrawPoster(const cEvent *event, int x, int y, int height, int border);
    void DecorateVideoFrame(void);
public:
    cStatusHeader(void);
    ~cStatusHeader(void);
    void Draw(void);
    void DrawInfoText(cGridElement *grid);
};

#endif //__TVGUIDE_STATUSHEADER_H

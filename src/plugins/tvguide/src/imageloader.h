#ifndef _TVGUIDE_IMAGELOADER_H
#define _TVGUIDE_IMAGELOADER_H

#define X_DISPLAY_MISSING

#include <vdr/osd.h>
#include <vdr/skins.h>
#include <Magick++.h>
#include "imagemagickwrapper.h"

class cImageLoader  : public cImageMagickWrapper {
public:
    cImageLoader();
    ~cImageLoader();
    cImage GetImage();
    bool LoadLogo(const cChannel *channel, int width, int height);
    bool LoadEPGImage(int eventID, int width, int height);
    bool LoadAdditionalEPGImage(cString name);
    bool LoadPoster(const char *poster, int width, int height, bool scale = true);
    bool LoadIcon(const char *cIcon, int size);
    bool LoadOsdElement(cString name, int width, int height);
    bool DrawVerticalText(std::string text, int width, int height, tColor color, std::string font, int size, int direction);
    void drawTextOnImageGM(Magick::Image& img, const std::string& text,
                           int x, int y, const std::string& font,
                           unsigned int pointSize, tColor fillColor);
    void rotateImage90DegreesClockwiseGM(const Magick::Image& src);
    void rotateImage90DegreesCounterClockwiseGM(const Magick::Image& src);
};

#endif //_TVGUIDE_IMAGELOADER_H

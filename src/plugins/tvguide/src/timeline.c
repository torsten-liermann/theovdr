#include "config.h"
#include "imageloader.h"
#include "timeline.h"

cTimeLine::cTimeLine(void) {
    lastClock = "";
    int x11, x21, y11, y21, x12, x22, y12, y22;
    if (config.displayMode == eVertical) {
        x11 = 0;
        x21 = geoManager.dateVieverWidth;
        y11 = geoManager.statusHeaderHeight + geoManager.clockHeight;
        y21 = geoManager.dateVieverHeight;
        x12 = 0;
        x22 = geoManager.timeLineWidth;
        y12 = geoManager.statusHeaderHeight + geoManager.channelHeaderHeight + geoManager.channelGroupsHeight;
        y22 = geoManager.osdHeight - geoManager.statusHeaderHeight - geoManager.channelHeaderHeight - geoManager.channelGroupsHeight - geoManager.footerHeight;
    } else { //if (config.displayMode == eHorizontal) {
        x11 = geoManager.clockWidth;
        x21 = geoManager.dateVieverWidth;
        y11 = geoManager.statusHeaderHeight;
        y21 = geoManager.dateVieverHeight;
        x12 = geoManager.channelHeaderWidth + geoManager.channelGroupsWidth;
        x22 = geoManager.osdWidth - geoManager.channelHeaderWidth - geoManager.channelGroupsWidth;
        y12 = geoManager.statusHeaderHeight;
        y22 = geoManager.timeLineHeight;
    }

    dateViewer = new cStyledPixmap(osdManager->CreatePixmap(__func__, "dateViewer", 1, cRect(x11, y11, x21, y21)));
    timeline = osdManager->CreatePixmap(__func__, "timeline", 2, cRect(x12, y12, x22, y22));
    clock = new cStyledPixmap(osdManager->CreatePixmap(__func__, "clock", 3, cRect(0, 
                                                                                   geoManager.statusHeaderHeight, 
                                                                                   geoManager.clockWidth, 
                                                                                   geoManager.clockHeight)));
}

cTimeLine::~cTimeLine(void) {
    if (clock)
        delete clock;
    osdManager->DestroyPixmap(timeBase);
    osdManager->DestroyPixmap(timeline);
    if (dateViewer)
        delete dateViewer;
}

void cTimeLine::Draw(void) {
    DrawDateViewer();
    DrawTimeline();
    DrawClock();
}

void cTimeLine::DrawDateViewer(void) {
     if (!dateViewer)
         return;

    cString weekDay = timeManager->GetWeekday();
    cString date = timeManager->GetDate();   
    if (config.style != eStyleGraphical) {
        dateViewer->SetColor(theme.Color(clrHeader), theme.Color(clrHeaderBlending));
        dateViewer->DrawBackground();
        dateViewer->DrawBorder();
        
    } else {
        cImage *imgBack = imgCache->GetOsdElement(oeDateViewer);
        if (imgBack)
            osdManager->DrawImage(dateViewer, cPoint(0, 0), *imgBack);
        else
            osdManager->Fill(dateViewer, clrTransparent);
    }
    tColor colorFont = theme.Color(clrButtonYellow);
    tColor colorFontBack = (config.style == eStyleFlat) ? theme.Color(clrHeader) : clrTransparent;

    if (config.displayMode == eVertical) {
        int textHeightWeekday = fontManager->FontTimeLineWeekday->Height();
        int textHeightDate = fontManager->FontTimeLineDate->Height();
        int weekdayWidth = fontManager->FontTimeLineWeekday->Width(*weekDay);
        int dateWidth = fontManager->FontTimeLineDate->Width(*date);
        int y = ((geoManager.dateVieverHeight - textHeightWeekday - textHeightDate) / 2);
        osdManager->DrawText(dateViewer, cPoint((geoManager.timeLineWidth - weekdayWidth) / 2, y), *weekDay, colorFont, colorFontBack, fontManager->FontTimeLineWeekday);
        osdManager->DrawText(dateViewer, cPoint((geoManager.timeLineWidth - dateWidth) / 2, y + textHeightWeekday), *date, colorFont, colorFontBack, fontManager->FontTimeLineDate);
    } else { //if (config.displayMode == eHorizontal) {
        cString strDate = cString::sprintf("%s %s", *weekDay, *date);
        int x = ((dateViewer->Width() - fontManager->FontTimeLineDateHorizontal->Width(*strDate)) / 2);
        int y = ((dateViewer->Height() - fontManager->FontTimeLineDateHorizontal->Height()) / 2);
        osdManager->DrawText(dateViewer, cPoint(x, y), *strDate, colorFont, colorFontBack, fontManager->FontTimeLineDateHorizontal);
    }
}

void cTimeLine::DrawTimeline(void) {
//    timeline->SetTile(true);
    osdManager->Fill(timeline, clrTransparent);
    tColor colorFont, colorBackground;

    int imgWidth = geoManager.timeLineGridWidth;
    int imgHeight = geoManager.timeLineGridHeight;
    const cImage *img1 = nullptr;
    const cImage *img2 = nullptr;
    if (config.style == eStyleGraphical) {
        img1 = imgCache->GetOsdElement(oeTimeline1);
        img2 = imgCache->GetOsdElement(oeTimeline2);
    } else {
        img1 = CreateBackgroundImage(imgWidth, imgHeight, theme.Color(clrTimeline1), theme.Color(clrTimeline1Blending));
        img2 = CreateBackgroundImage(imgWidth, imgHeight, theme.Color(clrTimeline2), theme.Color(clrTimeline2Blending));
    }
    const cImage *img = nullptr;
    if (!img1 || !img2)
        return;

    int halfHours;
    if (config.displayMode == eVertical)
        halfHours = config.displayMinutesVertical / 30 + 1;
    else
        halfHours = config.displayMinutesHorizontal / 30 + 1;

    time_t tStart = timeManager->GetStart();
    tm *t = localtime ( &tStart );

    int x = 2 * t->tm_hour + ((t->tm_min == 0) ? 0 : 1);

    int textWidth, posX, posY;
    cString timetext;
    for (int j = x; j < (x + halfHours); j++) {
        int i = (j >= 48) ? (j - 48) : j;
        if (i % 2 == 0) {
            img = img1;
            colorFont = theme.Color(clrTimeline2);
            colorBackground = (config.style == eStyleFlat) ? theme.Color(clrTimeline1) : clrTransparent;
            if (config.timeFormat == e12Hours) {
                if (i == 0)
                    timetext = cString::sprintf("12:00 PM");
                else if (i / 2 < 13)
                    timetext = cString::sprintf("%d:00 AM", i / 2);
                else
                    timetext = cString::sprintf("%d:00 PM", i / 2 - 12);
            } else {
                timetext = cString::sprintf("%d:00", i / 2);
            }
        } else {
            img = img2;
            colorFont = theme.Color(clrTimeline1);
            colorBackground = (config.style == eStyleFlat) ? theme.Color(clrTimeline2) : clrTransparent;
            if (config.timeFormat == e12Hours) {
                if (i == 1)
                    timetext = cString::sprintf("12:30 PM");
                else if (i / 2 < 13)
                    timetext = cString::sprintf("%d:30 AM", i / 2);
                else
                    timetext = cString::sprintf("%d:30 PM", i / 2 - 12);
            } else {
                timetext = cString::sprintf("%d:30", i / 2);
            }
        }
        if (config.displayMode == eVertical) {
            posY = (j - x) * geoManager.minutePixel * 30;
            osdManager->DrawImage(timeline, cPoint(0, posY), *img);
            if (config.style != eStyleGraphical) {
                DecorateTile(0, posY, imgWidth + 2, imgHeight);
            }
            textWidth = fontManager->FontTimeLineTime->Width(*timetext);
            osdManager->DrawText(timeline, cPoint((geoManager.timeLineWidth - textWidth) / 2, posY + 5), *timetext, colorFont, colorBackground, fontManager->FontTimeLineTime);
        } else { //if (config.displayMode == eHorizontal) {
            posX = (j - x) * geoManager.minutePixel * 30;
            osdManager->DrawImage(timeline, cPoint(posX, 0), *img);
            if (config.style != eStyleGraphical) {
                DecorateTile(posX, 0, imgWidth, imgHeight + 2);
            }
            if (dateViewer)
                osdManager->DrawText(timeline, cPoint(posX + 15, (dateViewer->Height() - fontManager->FontTimeLineTimeHorizontal->Height()) / 2), *timetext, colorFont, colorBackground, fontManager->FontTimeLineTimeHorizontal);
       }
    }
    DrawTimeIndicator();
    if (config.style != eStyleGraphical) {
        delete img1;
        delete img2;
    }
}

void cTimeLine::DecorateTile(int posX, int posY, int tileWidth, int tileHeight) {
    osdManager->DrawRectangle(timeline, cRect(posX, posY, tileWidth, 2), clrTransparent);          //top
    osdManager->DrawRectangle(timeline, cRect(posX, posY, 2, tileHeight), clrTransparent);         //left
    osdManager->DrawRectangle(timeline, cRect(posX, posY + tileHeight - 2, tileWidth, 2), clrTransparent);   //bottom
    osdManager->DrawRectangle(timeline, cRect(posX + tileWidth - 2, posY, 2, tileHeight), clrTransparent);   //right

    osdManager->DrawRectangle(timeline, cRect(2 + posX, posY + 2, tileWidth - 4, 1), theme.Color(clrBorder));            //top
    osdManager->DrawRectangle(timeline, cRect(2 + posX, posY + 2, 1, tileHeight - 4), theme.Color(clrBorder));           //left
    osdManager->DrawRectangle(timeline, cRect(2 + posX, posY + tileHeight - 3, tileWidth - 4, 1), theme.Color(clrBorder));     //bottom
    osdManager->DrawRectangle(timeline, cRect(posX + tileWidth - 3, posY + 2, 1, tileHeight - 4), theme.Color(clrBorder));     //right

    if (config.roundedCorners) {
        int borderRadius = 12;
        DrawRoundedCorners(posX, posY, tileWidth, tileHeight, borderRadius);
    }
}

void cTimeLine::DrawRoundedCorners(int posX, int posY, int width, int height, int radius) {
    osdManager->DrawEllipse(timeline, cRect(posX + 2, posY + 2, radius, radius), theme.Color(clrBorder), -2);
    osdManager->DrawEllipse(timeline, cRect(posX + 1, posY + 1, radius, radius), clrTransparent, -2);

    osdManager->DrawEllipse(timeline, cRect(posX + width - radius - 2, posY + 2, radius, radius), theme.Color(clrBorder), -1);
    osdManager->DrawEllipse(timeline, cRect(posX + width - radius - 1, posY + 1, radius, radius), clrTransparent, -1);

    if( height > 2 * radius) {
        osdManager->DrawEllipse(timeline, cRect(posX + 2, posY + height - radius - 2, radius, radius), theme.Color(clrBorder), -3);
        osdManager->DrawEllipse(timeline, cRect(posX + 1, posY + height - radius - 1, radius, radius), clrTransparent, -3);

        osdManager->DrawEllipse(timeline, cRect(posX + width - radius - 2, posY + height - radius - 2, radius, radius), theme.Color(clrBorder), -4);
        osdManager->DrawEllipse(timeline, cRect(posX + width - radius - 1, posY + height - radius - 1, radius, radius), clrTransparent, -4);
    }
}

cImage *cTimeLine::CreateBackgroundImage(int width, int height, tColor clrBgr, tColor clrBlend) {
    cImage *image = nullptr;
    if (config.style == eStyleBlendingDefault) {
        image = new cImage(cSize(width, height));
        image->Fill(clrBgr);
        int stepY = 0.5 * height / 64;
        int alpha = 0x00;
        tColor clr;
        for (int i = 0; i < 64; i++) {
            clr = AlphaBlend(clrBgr, clrBlend, alpha);
            for (int y = i * stepY; y < (i + 1) * stepY; y++) {
                for (int x = 0; x < width; x++) {
                    image->SetPixel(cPoint(x, y), clr);
                }
            }
            alpha += 0x04;
        }
    } else  if (config.style == eStyleBlendingMagick) {
        cImageLoader imgLoader;
        if (imgLoader.CreateBackground(clrBgr, clrBlend, width, height)) {
            image = new cImage(imgLoader.GetImage());
        }
    } else {
        image = new cImage(cSize(width, height));
        image->Fill(clrBgr);
    }
    return image;
}

bool cTimeLine::DrawClock(void) {
    if (!clock)
        return false;

    cString currentTime = timeManager->GetCurrentTime();
    if (strcmp(currentTime, lastClock)) {
       osdManager->Fill(clock, clrTransparent);
       const cFont *font = (config.displayMode == eVertical) ? fontManager->FontTimeLineTime : fontManager->FontTimeLineTimeHorizontal;
       int textHeight = font->Height();
       int clockTextWidth = font->Width(*currentTime);
       tColor colorFontBack = (config.style == eStyleFlat) ? theme.Color(clrHeader) : clrTransparent;
       if (config.style == eStyleGraphical) {
          clock->DrawBackgroundGraphical(bgClock);
       } else {
          clock->SetColor(theme.Color(clrHeader), theme.Color(clrHeaderBlending));
          clock->DrawBackground();
          clock->DrawBorder();
       }
       osdManager->DrawText(clock, cPoint((geoManager.clockWidth - clockTextWidth) / 2, (geoManager.clockHeight - textHeight) / 2), *currentTime, theme.Color(clrFont), colorFontBack, font);
       lastClock = currentTime;
       DrawTimeIndicator();
       return true;
    }
    return false;
}

void cTimeLine::DrawTimeIndicator(void) {
    if (!config.displayTimeBase)
        return;

    if (!timeManager->NowVisible()) {
        osdManager->Fill(timeBase, clrTransparent);
        return;
    }

    int deltaTime = (time(0) - timeManager->GetStart()) / 60;
    int deltaPixel = deltaTime * geoManager.minutePixel;
    timeBase = osdManager->DestroyPixmap(timeBase);
    int x1, x2, y1, y2;
    if (config.displayMode == eVertical) {
        x1 = 0;
        y1 = geoManager.statusHeaderHeight + geoManager.channelGroupsHeight + geoManager.channelHeaderHeight + deltaPixel - 2;
        x2 = geoManager.osdWidth;
        y2 = 4;
    } else {
        x1 = geoManager.channelGroupsWidth + geoManager.channelHeaderWidth + deltaPixel - 2;
        y1 = geoManager.statusHeaderHeight;
        x2 = 4;
        y2 = geoManager.timeLineHeight + config.channelRows * geoManager.rowHeight;
    }
    timeBase = osdManager->CreatePixmap(__func__, "timeBase", 3, cRect(x1, y1, x2, y2));
    osdManager->Fill(timeBase, clrTransparent);
    osdManager->DrawRectangle(timeBase, cRect(0, 0, timeBase->ViewPort().Width(), timeBase->ViewPort().Height()), theme.Color(clrTimeBase));
}

#ifndef __TVGUIDE_SETUP_H
#define __TVGUIDE_SETUP_H

#include <vdr/menuitems.h>
#include "config.h"
#include "fontmanager.h"
#include "imagecache.h"

extern cTVGuideConfig config;

class cTvguideSetup : public cMenuSetupPage {
    public:
        cTvguideSetup(void);
        ~cTvguideSetup();       
    private:
        cTVGuideConfig tmpConfig;
        void Setup(void);
    protected:
        virtual eOSState ProcessKey(eKeys Key);
        virtual void Store(void);

};

class cMenuSetupSubMenu : public cOsdMenu {
    protected:
        cTVGuideConfig *tmpConfig;
        virtual eOSState ProcessKey(eKeys Key);
        virtual void Set(void) = 0;
        cOsdItem *InfoItem(const char *label, const char *value);
        cString indent;
    public:
        cMenuSetupSubMenu(const char *Title, cTVGuideConfig *data);
};

class cMenuSetupGeneral : public cMenuSetupSubMenu {
    protected:
        eOSState ProcessKey(eKeys Key);
        cThemes themes;
        const char * timeFormatItems[2];
        const char * jumpMode[2];
        const char * blueMode[3];
        const char * numMode[2];
        void Set(void);
    public:
        cMenuSetupGeneral(cTVGuideConfig *data);
};

class cMenuSetupScreenLayout : public cMenuSetupSubMenu {
    protected:
        eOSState ProcessKey(eKeys Key);
        const char * displayModeItems[2];
        const char * hideChannelLogosItems[2];
        const char * logoExtensionItems[2];
        void Set(void);
    public:
        cMenuSetupScreenLayout(cTVGuideConfig *data);
};

class cMenuSetupFont : public cMenuSetupSubMenu {
    protected:
        cStringList fontNames;
        void Set(void);
    public:
        cMenuSetupFont(cTVGuideConfig *data);
};

class cMenuSetupFavorites : public cMenuSetupSubMenu {
    protected:
        char description1[256];
        char description2[256];
        char description3[256];
        char description4[256];
        const char * recFolderMode[3];
        const char * addSubtitleMode[3];
        const char * switchModeItems[3];
        char fixedFolder[256];
        void Set(void);
        eOSState ProcessKey(eKeys Key);
    public:
        cMenuSetupFavorites(cTVGuideConfig *data);
};

class cMenuSetupImageCache : public cMenuSetupSubMenu {
    protected:
        void Set(void);
    public:
        cMenuSetupImageCache(cTVGuideConfig *data);
};

#endif //__TVGUIDE_SETUP_H

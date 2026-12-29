#include <math.h>
#include <string>
#include <dirent.h>
#include <iostream>
#include <vdr/channels.h>

#include "config.h"
#include "imageloader.h"
#include "tools.h"

using namespace Magick;

cImageLoader::cImageLoader() {
}

cImageLoader::~cImageLoader() {
}

bool cImageLoader::LoadLogo(const cChannel *channel, int width, int height) {
    if (!channel || (width == 0)||(height==0))
        return false;
    std::string channelID = StrToLowerCase(*(channel->GetChannelID().ToString()));
    std::string logoLower = StrToLowerCase(channel->Name());
    cString extension;
    if (config.logoExtension == 0) {
        extension = "png";
    } else if (config.logoExtension == 1) {
        extension = "jpg";
    }
    bool success = false;
    if (config.logoPathSet) {
        success = LoadImage(channelID.c_str(), *config.logoPath, *extension);
        if (!success) {
            success = LoadImage(logoLower.c_str(), *config.logoPath, *extension);
        }
    }
    if (!success)
        success = LoadImage(channelID.c_str(), *config.logoPathDefault, *extension);
    if (!success)
        success = LoadImage(logoLower.c_str(), *config.logoPathDefault, *extension);
    if (success)
        buffer.sample(Geometry(width, height));
    return success;
}

bool cImageLoader::LoadEPGImage(int eventID, int width, int height) {
    if ((width == 0)||(height==0))
        return false;
    bool success = false;
    success = LoadImage(*cString::sprintf("%d", eventID), *config.epgImagePath, "jpg");
    if (!success)
        success = LoadImage(*cString::sprintf("%d_0", eventID), *config.epgImagePath, "jpg");
    if (!success)
        return false;
    buffer.sample( Geometry(width, height));
    return true;
}

bool cImageLoader::LoadAdditionalEPGImage(cString name) {
    int width = config.epgImageWidthLarge;
    int height = config.epgImageHeightLarge;
    if ((width == 0)||(height==0))
        return false;
    bool success = false;
    success = LoadImage(*name, *config.epgImagePath, "jpg");
    if (!success)
        return false;
    if (height != 0 || width != 0) {
        buffer.sample( Geometry(width, height));
    }
    return true;
}

bool cImageLoader::LoadPoster(const char *poster, int width, int height, bool scale) {
    if (LoadImage(poster)) {
        if (scale)
            buffer.sample(Geometry(width, height));
        return true;
    }
    return false;
}

bool cImageLoader::LoadIcon(const char *cIcon, int size) {
    if (size==0)
        return false;
    bool success = false;
    if (config.iconsPathSet) {
        cString iconPathTheme = cString::sprintf("%s%s/recmenuicons/", *config.iconPath, *config.themeName);
        success = LoadImage(cIcon, *iconPathTheme, "png");
        if (!success) {
            cString iconPath = cString::sprintf("%srecmenuicons/", *config.iconPath);
            success = LoadImage(cIcon, *iconPath, "png");
        }
    }
    if (!success) {
        cString iconPathTheme = cString::sprintf("%s%s/recmenuicons/", *config.iconPathDefault, *config.themeName);
        success = LoadImage(cIcon, *iconPathTheme, "png");
        if (!success) {
            cString iconPath = cString::sprintf("%srecmenuicons/", *config.iconPathDefault);
            success = LoadImage(cIcon, *iconPath, "png");
        }
    }
    if (!success)
        return false;
    buffer.sample(Geometry(size, size));
    return true;
}

bool cImageLoader::LoadOsdElement(cString name, int width, int height) {
    if ((width == 0)||(height==0))
        return false;
    bool success = false;
    if (config.iconsPathSet) {
        cString path = cString::sprintf("%s%s%s", *config.iconPath, *config.themeName, "/osdElements/");
        success = LoadImage(*name, *path, "png");
        if (!success) {
            path = cString::sprintf("%s%s", *config.iconPath, "/osdElements/");
            success = LoadImage(*name, *path, "png");
        }
    }
    if (!success) {
        cString path = cString::sprintf("%s%s%s", *config.iconPathDefault, *config.themeName, "/osdElements/");
        success = LoadImage(*name, *path, "png");
    }
    if (!success) {
        cString path = cString::sprintf("%s%s", *config.iconPathDefault, "/osdElements/");
        success = LoadImage(*name, *path, "png");
    }
    if (!success)
        return false;
    Geometry size(width, height);
    size.aspect(true);
    buffer.sample(size);
    return true;
}

bool cImageLoader::DrawVerticalText(std::string text, int width, int height, tColor color, std::string font, int size, int direction) {
#ifdef IMAGEMAGICK7
//    unsigned int offset;
    unsigned int RGB = QuantumRange;
#else
    unsigned int RGB = MaxRGB;
#endif
    try {
        // Create a image
        // Image blank_image( Geometry(640, 480), Color(RGB, RGB, RGB, 0));
        Image image(Geometry(width, height), Color(RGB, RGB, RGB, RGB)); // Transparent background

        // Draw some text on the image
        unsigned int pointSize = size;

        // Calculate position for roughly centered text (adjust as needed for precise centering)
        // This is a simplified centering; for perfect centering, you'd need to
        // measure text metrics first using queryFontMetrics or similar.
        int textX = 3; //(width - (text.length() * (pointSize / 2))) / 2; // rough estimate
        int textY = (height / 2) + (pointSize / 2); // rough estimate, places baseline at center

        drawTextOnImageGM(image, text, textX, textY, font, pointSize, color);

        // Rotate the image 90 degrees clockwise
        if (direction == topdown)
            rotateImage90DegreesClockwiseGM(image);

        // Rotate the image 90 degrees counter-clockwise
        else
            rotateImage90DegreesCounterClockwiseGM(image);

    } catch (Magick::Exception &error_) {
        esyslog ("tvguide: Caught Magick++ exception: %s", error_.what());
//        std::cout << "Caught Magick++ exception: " << error_.what() << std::endl;
        return 1;
    }
    return 0;
}

/**
 * @brief Draws text on a GraphicsMagick Image object.
 *
 * @param img The Image object to draw on.
 * @param text The text string to draw.
 * @param x The X-coordinate for the text's top-left corner.
 * @param y The Y-coordinate for the text's top-left corner.
 * @param font The font name (e.g., "Arial", "Times-Roman").
 * @param pointSize The font size in points.
 * @param fillColor The color of the text (e.g., "red", "blue", "rgb(255,0,0)").
 */
void cImageLoader::drawTextOnImageGM(Image& img, const std::string& text,
                       int x, int y, const std::string& font,
                       unsigned int pointSize, tColor fillColor) {
    Color color = Argb2Color(fillColor);
    img.font(font);
    img.fontPointsize(pointSize);
    img.fillColor(color);
    // In GraphicsMagick, annotate directly uses the provided coordinates as top-left
    // for simple text placement.
    img.annotate(text, Geometry(0, 0, x, y)); // x and y here are the absolute coordinates
}

/**
 * @brief Rotates a GraphicsMagick Image object by 90 degrees clockwise.
 *
 * @param src The source Image object.
 * @return A new Image object representing the rotated image.
 */
void cImageLoader::rotateImage90DegreesClockwiseGM(const Image& src) {
    buffer = src; // Create a copy to rotate
    buffer.rotate(90); // Rotate by 90 degrees clockwise
}

/**
 * @brief Rotates a GraphicsMagick Image object by 90 degrees counter-clockwise.
 *
 * @param src The source Image object.
 * @return A new Image object representing the rotated image.
 */
void cImageLoader::rotateImage90DegreesCounterClockwiseGM(const Image& src) {
    buffer = src; // Create a copy to rotate
    buffer.rotate(-90); // Rotate by -90 degrees (counter-clockwise)
//    buffer.write("/tmp/rotated_image_90_counterclockwise_gm.png");
}

cImage cImageLoader::GetImage() {
    return CreateImageCopy();
}

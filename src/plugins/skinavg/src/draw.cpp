/* SPDX-License-Identifier: GPL-2.0-only */
#include "draw.h"
#include "theme.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace skinavg {

tColor ScaleAlpha(tColor c, int cov255)
{
    int a = ((c >> 24) & 0xFF) * cov255 / 255;
    return (static_cast<tColor>(a) << 24) | (c & 0x00FFFFFFU);
}

tColor BlendOver(tColor fg, tColor bg)
{
    int af = (fg >> 24) & 0xFF;
    if (af == 255) return fg;
    if (af == 0) return bg;
    int ab = (bg >> 24) & 0xFF;
    if (ab == 0) return fg;
    int inv = 255 - af;
    int ao = af + (ab * inv) / 255;
    if (ao == 0) return 0;
    int rf = (fg >> 16) & 0xFF, gf = (fg >> 8) & 0xFF, bf = fg & 0xFF;
    int rb = (bg >> 16) & 0xFF, gb = (bg >> 8) & 0xFF, bb = bg & 0xFF;
    int r = (rf * af + rb * ab * inv / 255) / ao;
    int g = (gf * af + gb * ab * inv / 255) / ao;
    int b = (bf * af + bb * ab * inv / 255) / ao;
    return (static_cast<tColor>(ao) << 24) | (static_cast<tColor>(r) << 16) |
           (static_cast<tColor>(g) << 8) | static_cast<tColor>(b);
}

static void ImgFillRect(cImage &img, int x, int y, int w, int h, tColor col)
{
    int iw = img.Width(), ih = img.Height();
    for (int dy = 0; dy < h; dy++) {
        int py = y + dy;
        if (py < 0 || py >= ih) continue;
        for (int dx = 0; dx < w; dx++) {
            int px = x + dx;
            if (px < 0 || px >= iw) continue;
            img.SetPixel(cPoint(px, py), col);
        }
    }
}

static void ImgLine(cImage &img, int x0, int y0, int x1, int y1, int thick, tColor col)
{
    int steps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    if (steps <= 0) {
        ImgFillRect(img, x0, y0, thick, thick, col);
        return;
    }
    for (int i = 0; i <= steps; i++) {
        int px = x0 + (x1 - x0) * i / steps;
        int py = y0 + (y1 - y0) * i / steps;
        ImgFillRect(img, px, py, thick, thick, col);
    }
}

static void ImgTriangleRight(cImage &img, int x, int y, int w, int h, tColor col)
{
    int half = h / 2;
    for (int dy = 0; dy < h; dy++) {
        int dist = std::abs(dy - half);
        int span = std::max(1, w * (half - dist + 1) / std::max(1, half + 1));
        ImgFillRect(img, x, y + dy, span, 1, col);
    }
}

static void ImgTriangleLeft(cImage &img, int x, int y, int w, int h, tColor col)
{
    int half = h / 2;
    for (int dy = 0; dy < h; dy++) {
        int dist = std::abs(dy - half);
        int span = std::max(1, w * (half - dist + 1) / std::max(1, half + 1));
        ImgFillRect(img, x + w - span, y + dy, span, 1, col);
    }
}

static void ImgRing(cImage &img, float cx, float cy, float rOut, float rIn, tColor fg, tColor bg, bool halfRight = false)
{
    int iw = img.Width(), ih = img.Height();
    for (int y = 0; y < ih; y++) {
        for (int x = 0; x < iw; x++) {
            float dx = static_cast<float>(x) + 0.5f - cx;
            float dy = static_cast<float>(y) + 0.5f - cy;
            float d = sqrtf(dx * dx + dy * dy);
            float covOut = std::clamp(rOut + 0.5f - d, 0.0f, 1.0f);
            float covIn = (rIn > 0.0f) ? std::clamp(rIn + 0.5f - d, 0.0f, 1.0f) : 0.0f;
            float cov = std::max(0.0f, covOut - covIn);
            if (halfRight && dx < 0.0f)
                cov = covOut; /* left half filled, right half hollow */
            int c255 = static_cast<int>(cov * 255.0f + 0.5f);
            if (c255 <= 0) continue;
            tColor px = (c255 >= 255) ? fg : BlendOver(ScaleAlpha(fg, c255), bg);
            img.SetPixel(cPoint(x, y), px);
        }
    }
}

cSize cShapeCache::IconSize(IconKind kind) const
{
    switch (kind) {
        case IconKind::Pulse:       return cSize(26, 20);
        case IconKind::Lock:        return cSize(12, 14);
        case IconKind::Radio:       return cSize(14, 14);
        case IconKind::Folder:      return cSize(16, 14);
        case IconKind::CutMarks:    return cSize(14, 14);
        case IconKind::WarnError:   return cSize(15, 14);
        case IconKind::Speaker:     return cSize(18, 16);
        case IconKind::Mute:        return cSize(18, 16);
        case IconKind::SignalBars:  return cSize(18, 14);
        case IconKind::AudioStereo: return cSize(18, 12);
        case IconKind::AudioLeft:   return cSize(18, 12);
        case IconKind::AudioRight:  return cSize(18, 12);
        case IconKind::TimerHollow: return cSize(14, 14);
        case IconKind::TimerHalf:   return cSize(14, 14);
        case IconKind::Play:
        case IconKind::Pause:
        case IconKind::FFwd:
        case IconKind::FRew:
        case IconKind::SFwd:
        case IconKind::SRew:        return cSize(14, 14);
    }
    return cSize(14, 14);
}

void cShapeCache::Clear()
{
    masks_.clear();
    corners_.clear();
    dots_.clear();
    icons_.clear();
}

const cShapeCache::CornerMask &cShapeCache::GetMask(int radius)
{
    for (const auto &m : masks_) {
        if (m.radius == radius)
            return m;
    }
    CornerMask m;
    m.radius = radius;
    m.cov.resize(radius * radius);
    const float rf = static_cast<float>(radius);
    for (int dy = 0; dy < radius; dy++) {
        for (int dx = 0; dx < radius; dx++) {
            float fx = rf - static_cast<float>(dx) - 0.5f;
            float fy = rf - static_cast<float>(dy) - 0.5f;
            float dist = sqrtf(fx * fx + fy * fy);
            float cov = std::clamp(rf + 0.5f - dist, 0.0f, 1.0f);
            m.cov[dy * radius + dx] = static_cast<unsigned char>(cov * 255.0f + 0.5f);
        }
    }
    masks_.push_back(std::move(m));
    return masks_.back();
}

const cShapeCache::CornerSet &cShapeCache::GetCorners(int radius, tColor fg, tColor bg)
{
    for (const auto &c : corners_) {
        if (c.radius == radius && c.fg == fg && c.bg == bg)
            return c;
    }
    if (corners_.size() > 96)
        corners_.clear();
    const CornerMask &mask = GetMask(radius);
    CornerSet cs{radius, fg, bg,
                 cImage(cSize(radius, radius)),
                 cImage(cSize(radius, radius)),
                 cImage(cSize(radius, radius)),
                 cImage(cSize(radius, radius))};
    for (int dy = 0; dy < radius; dy++) {
        for (int dx = 0; dx < radius; dx++) {
            int c255 = mask.cov[dy * radius + dx];
            tColor px;
            if (c255 <= 0)
                px = bg;
            else if (c255 >= 255)
                px = fg;
            else
                px = BlendOver(ScaleAlpha(fg, c255), bg);
            cs.tl.SetPixel(cPoint(dx, dy), px);
            cs.tr.SetPixel(cPoint(radius - 1 - dx, dy), px);
            cs.bl.SetPixel(cPoint(dx, radius - 1 - dy), px);
            cs.br.SetPixel(cPoint(radius - 1 - dx, radius - 1 - dy), px);
        }
    }
    corners_.push_back(std::move(cs));
    return corners_.back();
}

const cShapeCache::DotEntry &cShapeCache::GetDot(int rx, int ry, tColor fg, tColor bg)
{
    for (const auto &d : dots_) {
        if (d.rx == rx && d.ry == ry && d.fg == fg && d.bg == bg)
            return d;
    }
    if (dots_.size() > 64)
        dots_.clear();
    int w = 2 * rx + 3;
    int h = 2 * ry + 3;
    int cx = rx + 1;
    int cy = ry + 1;
    DotEntry de{rx, ry, fg, bg, cImage(cSize(w, h))};
    const float edge = 1.0f / static_cast<float>(std::max(1, std::min(rx, ry)));
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float nx = static_cast<float>(x - cx) / static_cast<float>(rx);
            float ny = static_cast<float>(y - cy) / static_cast<float>(ry);
            float dist = sqrtf(nx * nx + ny * ny);
            float cov = std::clamp((1.0f + 0.5f * edge - dist) / edge, 0.0f, 1.0f);
            int c255 = static_cast<int>(cov * 255.0f + 0.5f);
            tColor px;
            if (c255 <= 0)
                px = bg;
            else if (c255 >= 255)
                px = fg;
            else
                px = BlendOver(ScaleAlpha(fg, c255), bg);
            de.img.SetPixel(cPoint(x, y), px);
        }
    }
    dots_.push_back(std::move(de));
    return dots_.back();
}

const cShapeCache::IconEntry &cShapeCache::GetIcon(IconKind kind, tColor fg, tColor bg)
{
    for (const auto &e : icons_) {
        if (e.kind == kind && e.fg == fg && e.bg == bg)
            return e;
    }
    if (icons_.size() > 128)
        icons_.clear();

    cSize sz = IconSize(kind);
    IconEntry entry{kind, fg, bg, cImage(sz)};
    cImage &img = entry.img;
    ImgFillRect(img, 0, 0, sz.Width(), sz.Height(), bg);

    switch (kind) {
        case IconKind::Pulse: {
            /* Exact match to tvguide's cShapeCache::DrawPulseMark */
            static const int pts[][2] = {{0, 10}, {6, 10}, {9, 2}, {14, 17}, {18, 8}, {23, 8}};
            for (int s = 0; s < 5; s++)
                ImgLine(img, pts[s][0], pts[s][1], pts[s + 1][0], pts[s + 1][1], 2, fg);
            break;
        }
        case IconKind::Lock: {
            /* Crisp padlock: shackle + solid body + keyhole */
            ImgFillRect(img, 3, 1, 6, 2, fg);
            ImgFillRect(img, 2, 2, 2, 4, fg);
            ImgFillRect(img, 8, 2, 2, 4, fg);
            ImgFillRect(img, 1, 6, 10, 7, fg);
            ImgFillRect(img, 5, 8, 2, 3, bg);
            break;
        }
        case IconKind::Radio: {
            /* Broadcast tower + waves */
            ImgFillRect(img, 6, 6, 2, 7, fg);
            ImgFillRect(img, 4, 12, 6, 1, fg);
            ImgFillRect(img, 5, 4, 4, 3, fg);
            ImgFillRect(img, 2, 3, 1, 5, fg);
            ImgFillRect(img, 11, 3, 1, 5, fg);
            ImgFillRect(img, 0, 2, 1, 7, fg);
            ImgFillRect(img, 13, 2, 1, 7, fg);
            break;
        }
        case IconKind::Folder: {
            /* Clean folder silhouette */
            ImgFillRect(img, 1, 2, 6, 2, fg);
            ImgFillRect(img, 1, 4, 14, 9, fg);
            ImgFillRect(img, 2, 5, 12, 1, bg);
            break;
        }
        case IconKind::CutMarks: {
            /* Film/cut bracket with dashed cut line */
            ImgFillRect(img, 1, 2, 2, 10, fg);
            ImgFillRect(img, 1, 2, 4, 2, fg);
            ImgFillRect(img, 1, 10, 4, 2, fg);
            ImgFillRect(img, 11, 2, 2, 10, fg);
            ImgFillRect(img, 9, 2, 4, 2, fg);
            ImgFillRect(img, 9, 10, 4, 2, fg);
            ImgFillRect(img, 6, 1, 2, 3, fg);
            ImgFillRect(img, 6, 6, 2, 2, fg);
            ImgFillRect(img, 6, 10, 2, 3, fg);
            break;
        }
        case IconKind::WarnError: {
            /* Filled warning triangle with '!' */
            for (int y = 1; y <= 12; y++) {
                int half = (y * 6) / 12;
                ImgFillRect(img, 7 - half, y, 2 * half + 1, 1, fg);
            }
            ImgFillRect(img, 7, 4, 1, 5, bg);
            ImgFillRect(img, 7, 10, 1, 2, bg);
            break;
        }
        case IconKind::Speaker: {
            /* Speaker cone + 2 sound arcs */
            ImgFillRect(img, 1, 5, 4, 6, fg);
            for (int i = 0; i < 5; i++)
                ImgFillRect(img, 5 + i, 5 - i, 1, 6 + 2 * i, fg);
            ImgFillRect(img, 12, 5, 2, 6, fg);
            ImgFillRect(img, 15, 3, 2, 10, fg);
            break;
        }
        case IconKind::Mute: {
            /* Speaker cone + X */
            ImgFillRect(img, 1, 5, 4, 6, fg);
            for (int i = 0; i < 4; i++)
                ImgFillRect(img, 5 + i, 5 - i, 1, 6 + 2 * i, fg);
            ImgLine(img, 11, 4, 16, 11, 2, fg);
            ImgLine(img, 16, 4, 11, 11, 2, fg);
            break;
        }
        case IconKind::SignalBars: {
            static const int heights[4] = {5, 11, 8, 4};
            for (int i = 0; i < 4; i++)
                ImgFillRect(img, i * 5, 13 - heights[i], 3, heights[i], fg);
            break;
        }
        case IconKind::AudioStereo: {
            ImgRing(img, 5.5f, 6.0f, 4.5f, 2.3f, fg, bg);
            ImgRing(img, 12.5f, 6.0f, 4.5f, 2.3f, fg, bg);
            break;
        }
        case IconKind::AudioLeft: {
            ImgRing(img, 5.5f, 6.0f, 4.5f, 0.0f, fg, bg);
            ImgRing(img, 12.5f, 6.0f, 4.5f, 2.8f, ScaleAlpha(fg, 110), bg);
            break;
        }
        case IconKind::AudioRight: {
            ImgRing(img, 5.5f, 6.0f, 4.5f, 2.8f, ScaleAlpha(fg, 110), bg);
            ImgRing(img, 12.5f, 6.0f, 4.5f, 0.0f, fg, bg);
            break;
        }
        case IconKind::TimerHollow: {
            ImgRing(img, 7.0f, 7.0f, 5.5f, 3.2f, fg, bg, false);
            break;
        }
        case IconKind::TimerHalf: {
            ImgRing(img, 7.0f, 7.0f, 5.5f, 3.2f, fg, bg, true);
            break;
        }
        case IconKind::Play: {
            ImgTriangleRight(img, 2, 1, 10, 12, fg);
            break;
        }
        case IconKind::Pause: {
            ImgFillRect(img, 2, 1, 4, 12, fg);
            ImgFillRect(img, 8, 1, 4, 12, fg);
            break;
        }
        case IconKind::FFwd: {
            ImgTriangleRight(img, 0, 2, 7, 10, fg);
            ImgTriangleRight(img, 7, 2, 7, 10, fg);
            break;
        }
        case IconKind::FRew: {
            ImgTriangleLeft(img, 0, 2, 7, 10, fg);
            ImgTriangleLeft(img, 7, 2, 7, 10, fg);
            break;
        }
        case IconKind::SFwd: {
            ImgFillRect(img, 0, 1, 3, 12, fg);
            ImgTriangleRight(img, 5, 1, 9, 12, fg);
            break;
        }
        case IconKind::SRew: {
            ImgTriangleLeft(img, 0, 1, 9, 12, fg);
            ImgFillRect(img, 11, 1, 3, 12, fg);
            break;
        }
    }

    icons_.push_back(std::move(entry));
    return icons_.back();
}

void cShapeCache::FillRoundedRect(cPixmap *pm, int x, int y, int w, int h, int radius, tColor fg, tColor bg)
{
    if (!pm || w <= 0 || h <= 0)
        return;
    int r = std::min(radius, std::min(w / 2, h / 2));
    if (r <= 1) {
        pm->DrawRectangle(cRect(x, y, w, h), fg);
        return;
    }
    const CornerSet &cs = GetCorners(r, fg, bg);
    if (w > 2 * r)
        pm->DrawRectangle(cRect(x + r, y, w - 2 * r, h), fg);
    if (h > 2 * r) {
        pm->DrawRectangle(cRect(x, y + r, r, h - 2 * r), fg);
        pm->DrawRectangle(cRect(x + w - r, y + r, r, h - 2 * r), fg);
    }
    pm->DrawImage(cPoint(x, y), cs.tl);
    pm->DrawImage(cPoint(x + w - r, y), cs.tr);
    pm->DrawImage(cPoint(x, y + h - r), cs.bl);
    pm->DrawImage(cPoint(x + w - r, y + h - r), cs.br);
}

void cShapeCache::DrawDot(cPixmap *pm, int cx, int cy, int rx, int ry, tColor fg, tColor bg)
{
    if (!pm || rx <= 0 || ry <= 0)
        return;
    const DotEntry &de = GetDot(rx, ry, fg, bg);
    pm->DrawImage(cPoint(cx - rx - 1, cy - ry - 1), de.img);
}

void cShapeCache::DrawIcon(cPixmap *pm, IconKind kind, int x, int y, tColor fg, tColor bg)
{
    if (!pm)
        return;
    const IconEntry &ie = GetIcon(kind, fg, bg);
    pm->DrawImage(cPoint(x, y), ie.img);
}

cShapeCache &Shapes()
{
    static cShapeCache instance;
    return instance;
}

void MessageColors(eMessageType type, tColor &fg, tColor &bg, tColor &accent)
{
    switch (type) {
        case mtStatus:
            fg = ThemeColor(clrMessageStatusFg);
            bg = ThemeColor(clrMessageStatusBg);
            accent = ThemeColor(clrMessageStatusAccent);
            break;
        case mtInfo:
            fg = ThemeColor(clrMessageInfoFg);
            bg = ThemeColor(clrMessageInfoBg);
            accent = ThemeColor(clrMessageInfoAccent);
            break;
        case mtWarning:
            fg = ThemeColor(clrMessageWarningFg);
            bg = ThemeColor(clrMessageWarningBg);
            accent = ThemeColor(clrMessageWarningAccent);
            break;
        case mtError:
        default:
            fg = ThemeColor(clrMessageErrorFg);
            bg = ThemeColor(clrMessageErrorBg);
            accent = ThemeColor(clrMessageErrorAccent);
            break;
    }
}

void DrawMessageBanner(cPixmap *pm, int x, int y, int w, int h, int radius,
                       eMessageType type, const std::string &text,
                       const cFont *font, tColor outerBg)
{
    if (!pm || !font || w <= 0 || h <= 0)
        return;
    tColor fg, bg, accent;
    MessageColors(type, fg, bg, accent);
    Shapes().FillRoundedRect(pm, x, y, w, h, radius, bg, outerBg);
    /* Left color accent bar inside banner */
    Shapes().FillRoundedRect(pm, x + 5, y + 5, 5, std::max(4, h - 10), 2, accent, bg);

    int iconSpace = 0;
    if (type == mtWarning || type == mtError) {
        Shapes().DrawIcon(pm, IconKind::WarnError, x + 16, y + (h - 14) / 2, accent, bg);
        iconSpace = 22;
    } else {
        Shapes().DrawDot(pm, x + 21, y + h / 2, 4, 4, accent, bg);
        iconSpace = 18;
    }

    int tx = x + 16 + iconSpace;
    int tw = std::max(20, w - (tx - x) - 12);
    std::string fitted = FitText(text, tw, font);
    pm->DrawText(cPoint(tx, y + (h - font->Height()) / 2), fitted.c_str(), fg, bg, font, tw, font->Height(), taLeft);
}

std::string FitText(const std::string &text, int maxWidth, const cFont *font)
{
    if (!font || maxWidth <= 0 || text.empty())
        return "";
    if (font->Width(text.c_str()) <= maxWidth)
        return text;

    static const char *ellipsis = "...";
    int ellWidth = font->Width(ellipsis);
    if (ellWidth > maxWidth)
        return "";

    std::vector<size_t> ends;
    size_t i = 0, n = text.size();
    while (i < n) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        size_t step = 1;
        if (c < 0x80) step = 1;
        else if ((c & 0xE0) == 0xC0) step = 2;
        else if ((c & 0xF0) == 0xE0) step = 3;
        else if ((c & 0xF8) == 0xF0) step = 4;
        if (i + step > n) step = n - i;
        i += step;
        ends.push_back(i);
    }
    if (ends.empty())
        return "";

    int lo = 1;
    int hi = static_cast<int>(ends.size());
    int best = 0;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        std::string cand = text.substr(0, ends[mid - 1]);
        while (!cand.empty() && (cand.back() == ' ' || cand.back() == '\t'))
            cand.pop_back();
        if (cand.empty()) {
            lo = mid + 1;
            continue;
        }
        cand += ellipsis;
        if (font->Width(cand.c_str()) <= maxWidth) {
            best = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    if (best <= 0)
        return ellipsis;
    std::string out = text.substr(0, ends[best - 1]);
    while (!out.empty() && (out.back() == ' ' || out.back() == '\t'))
        out.pop_back();
    out += ellipsis;
    return out;
}

std::string NowClock()
{
    time_t now = time(nullptr);
    struct tm lt;
    localtime_r(&now, &lt);
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d", lt.tm_hour, lt.tm_min);
    return buf;
}

const char *GermanWeekday(time_t t)
{
    static const char *days[7] = {
        "Sonntag", "Montag", "Dienstag", "Mittwoch",
        "Donnerstag", "Freitag", "Samstag"
    };
    struct tm lt;
    localtime_r(&t, &lt);
    if (lt.tm_wday >= 0 && lt.tm_wday < 7)
        return days[lt.tm_wday];
    return "";
}

std::string FormatShortDate(time_t t)
{
    static const char *wd[7] = {"So", "Mo", "Di", "Mi", "Do", "Fr", "Sa"};
    struct tm lt;
    localtime_r(&t, &lt);
    char buf[24];
    const char *w = (lt.tm_wday >= 0 && lt.tm_wday < 7) ? wd[lt.tm_wday] : "";
    snprintf(buf, sizeof(buf), "%s %02d.%02d.", w, lt.tm_mday, lt.tm_mon + 1);
    return buf;
}

std::string FormatDayDate(time_t t)
{
    struct tm lt;
    localtime_r(&t, &lt);
    char buf[40];
    snprintf(buf, sizeof(buf), "%s, %02d.%02d.", GermanWeekday(t), lt.tm_mday, lt.tm_mon + 1);
    return buf;
}

std::string FormatTimeHM(time_t t)
{
    struct tm lt;
    localtime_r(&t, &lt);
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d", lt.tm_hour, lt.tm_min);
    return buf;
}

std::string FormatDurationMin(int seconds)
{
    if (seconds < 0) return "";
    if (seconds > 0 && seconds < 30) return "< 1 Min.";
    int mins = (seconds + 30) / 60;
    char buf[24];
    if (mins >= 60)
        snprintf(buf, sizeof(buf), "%d:%02d h", mins / 60, mins % 60);
    else
        snprintf(buf, sizeof(buf), "%d Min.", mins);
    return buf;
}

std::string FormatHMS(int seconds)
{
    if (seconds < 0) seconds = 0;
    int h = seconds / 3600;
    int m = (seconds % 3600) / 60;
    int s = seconds % 60;
    char buf[24];
    snprintf(buf, sizeof(buf), "%d:%02d:%02d", h, m, s);
    return buf;
}

int ParseTimeSeconds(const std::string &s)
{
    if (s.empty()) return -1;
    const char *p = s.c_str();
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '-') return -1;
    int h = 0, m = 0, sec = 0;
    if (sscanf(p, "%d:%d:%d", &h, &m, &sec) == 3 && h >= 0 && m >= 0 && sec >= 0)
        return h * 3600 + m * 60 + sec;
    if (sscanf(p, "%d:%d", &m, &sec) == 2 && m >= 0 && sec >= 0)
        return m * 60 + sec;
    return -1;
}

void DrawProgressBar(cPixmap *pm, int x, int y, int w, int h, int pct,
                     tColor fillCol, tColor trackCol, tColor outerBg)
{
    if (!pm || w <= 0 || h <= 0)
        return;
    int r = h / 2;
    Shapes().FillRoundedRect(pm, x, y, w, h, r, trackCol, outerBg);
    if (pct > 0) {
        int clamped = std::clamp(pct, 0, 100);
        int fw = std::max(h, w * clamped / 100);
        fw = std::min(fw, w);
        Shapes().FillRoundedRect(pm, x, y, fw, h, r, fillCol, trackCol);
    }
}

int DrawPill(cPixmap *pm, int x, int y, int h, const char *label,
             tColor fg, tColor bg, tColor outerBg, const cFont *font)
{
    if (!pm || !label || !*label || !font)
        return 0;
    int padX = 6;
    int pw = font->Width(label) + 2 * padX;
    Shapes().FillRoundedRect(pm, x, y, pw, h, 4, bg, outerBg);
    pm->DrawText(cPoint(x + padX, y + (h - font->Height()) / 2), label, fg, bg, font, pw - 2 * padX, font->Height(), taCenter);
    return pw;
}

int64_t NowMicros()
{
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

bool Surface::Open(int left, int top, int w, int h)
{
    Close();
    width = w;
    height = h;
    osd = cOsdProvider::NewOsd(left, top);
    if (!osd)
        return false;
    if (cOsdProvider::SupportsTrueColor()) {
        tArea a32 = {0, 0, w - 1, h - 1, 32};
        if (osd->SetAreas(&a32, 1) == oeOk) {
            pm = osd->CreatePixmap(1, cRect(0, 0, w, h));
            if (pm) {
                pm->Clear();
                trueColor = true;
                return true;
            }
        }
    }
    tArea a8 = {0, 0, w - 1, h - 1, 8};
    if (osd->SetAreas(&a8, 1) != oeOk) {
        tArea a4 = {0, 0, w - 1, h - 1, 4};
        if (osd->SetAreas(&a4, 1) != oeOk) {
            Close();
            return false;
        }
    }
    trueColor = false;
    return true;
}

void Surface::Close()
{
    if (osd && pm) {
        osd->DestroyPixmap(pm);
        pm = nullptr;
    }
    delete osd;
    osd = nullptr;
    trueColor = false;
    width = 0;
    height = 0;
}

} // namespace skinavg

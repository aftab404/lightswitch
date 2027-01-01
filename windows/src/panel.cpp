#include "app.h"
#include <algorithm>
#include <cmath>
#include <commctrl.h>
#include <d2d1.h>
#include <dwrite.h>
#include <map>
#include <shellscalingapi.h>
#include <uiautomation.h>
#include <windowsx.h>

namespace panel {
std::function<void()> onHide = [] {};

// The Mac's measures, in units of 1/96 inch.
namespace layout {
constexpr float width = 680, searchHeight = 56, rowHeight = 46, sectionTitleHeight = 28, listPadding = 8, cornerRadius = 26;
/// Fewer where they wouldn't fit, like a small screen with everything at 200%.
static int maxVisibleRows = 8;
/// See-through space around the card for its shadow.
constexpr float margin = 40;
/// Where the text of the search field starts and ends, in the card.
constexpr float searchLeft = 54, searchRight = width - 20;
}

static constexpr UINT drawMessage = WM_APP + 1, hideMessage = WM_APP + 2;
enum Timer : UINT_PTR { caretTimer = 1, numbersTimer, hideTimer };

static Model* model;
static HWND window, field;
static float scale = 1;
static POINT cardOrigin; // the top left corner of the card on the screen, in pixels
static bool isShown, isDrawPending, isFaded, showsNumbers, caretIsOn, isSelectingText, isSettingText;
static UINT numbersModifier = MOD_ALT;
static float scroll;
static int scrolledSelection = -1, scrolledList = -1;
static std::wstring announced;
static HWND before; // the window you were in
static DWORD shownAt;

static Com<ID2D1Factory> d2d;
static Com<IDWriteFactory> dwrite;
static Com<ID2D1DCRenderTarget> target;
static Com<ID2D1SolidColorBrush> brush;
static Com<IDWriteTextFormat> searchFont, titleFont, subtitleFont, sectionFont, badgeFont, messageFont;
static HDC canvas;
static HBITMAP canvasBitmap;
static SIZE canvasSize, drawnSize;

// MARK: Colours

using Color = D2D1_COLOR_F;
static Color rgb(COLORREF color, float alpha = 1) {
    return {GetRValue(color) / 255.f, GetGValue(color) / 255.f, GetBValue(color) / 255.f, alpha};
}
static Color faded(Color color, float alpha) {
    color.a *= alpha;
    return color;
}

struct Colors {
    Color card, edge, text, separator, selection, selectedText, badge, selectedBadge;
    /// How strong the second line and the badge are, and the placeholder.
    float detail = 0.58f, placeholder = 0.4f;
};
static Colors colors;

static DWORD themeValue(const wchar_t* key, const wchar_t* name, DWORD standard) {
    DWORD value = 0, size = sizeof value;
    return RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_DWORD, nullptr, &value, &size) ? standard : value;
}

static void readColors() {
    HIGHCONTRASTW contrast = {};
    contrast.cbSize = sizeof contrast;
    if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof contrast, &contrast, 0) && (contrast.dwFlags & HCF_HIGHCONTRASTON)) {
        const Color text = rgb(GetSysColor(COLOR_WINDOWTEXT)), selected = rgb(GetSysColor(COLOR_HIGHLIGHTTEXT));
        colors = {rgb(GetSysColor(COLOR_WINDOW)), text, text, text, rgb(GetSysColor(COLOR_HIGHLIGHT)), selected, {0, 0, 0, 0}, {0, 0, 0, 0}, 1, 1};
        return;
    }
    const bool isDark = !themeValue(L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", 1);
    const COLORREF accent = themeValue(L"Software\\Microsoft\\Windows\\DWM", L"AccentColor", RGB(0, 120, 212)) & 0xFFFFFF;
    const Color text = isDark ? rgb(RGB(255, 255, 255), 0.92f) : rgb(RGB(0, 0, 0), 0.88f);
    colors = Colors{};
    colors.card = isDark ? rgb(RGB(40, 40, 43)) : rgb(RGB(248, 248, 250));
    // A dark card gets a light edge, so it stands out from dark windows. A light one has its shadow for that.
    colors.edge = isDark ? rgb(RGB(255, 255, 255), 0.14f) : Color{0, 0, 0, 0};
    colors.text = text;
    colors.separator = faded(text, 0.12f);
    colors.badge = faded(text, 0.09f);
    colors.selection = rgb(accent);
    // White, unless that's too faint on the accent colour, as WCAG measures it. Then black always has enough contrast.
    auto linear = [](float value) { return value <= 0.04045f ? value / 12.92f : std::pow((value + 0.055f) / 1.055f, 2.4f); };
    const float luminance = 0.2126f * linear(colors.selection.r) + 0.7152f * linear(colors.selection.g) + 0.0722f * linear(colors.selection.b);
    const bool isBlack = 1.05f / (luminance + 0.05f) < 4.5f;
    colors.selectedText = isBlack ? Color{0, 0, 0, 1} : Color{1, 1, 1, 1};
    colors.selectedBadge = isBlack ? Color{1, 1, 1, 0.2f} : Color{0, 0, 0, 0.2f};
}

// MARK: Where things are

static bool hasSectionTitle() { return model->firstAppIndex() >= 0; }

/// The top of a row in the list, and the list's whole height.
static float rowTop(int index) {
    return layout::listPadding + float(index) * layout::rowHeight + (hasSectionTitle() && index >= model->firstAppIndex() ? layout::sectionTitleHeight : 0);
}
static float listHeight() { return rowTop(int(model->results().size())) + layout::listPadding; }

/// What's in view of the list: as many rows as fit, and the Applications title unless it starts below them.
static float visibleListHeight() {
    const int rows = std::min(int(model->results().size()), layout::maxVisibleRows);
    if (rows == 0) return 0;
    const bool showsTitle = hasSectionTitle() && model->firstAppIndex() < layout::maxVisibleRows;
    return float(rows) * layout::rowHeight + layout::listPadding * 2 + (showsTitle ? layout::sectionTitleHeight : 0);
}

static float cardHeight() {
    if (!model->results().empty()) return layout::searchHeight + 1 + visibleListHeight();
    return model->query().empty() ? layout::searchHeight : layout::searchHeight + 1 + layout::rowHeight;
}

static void clampScroll() { scroll = std::clamp(scroll, 0.f, std::max(0.f, listHeight() - visibleListHeight())); }

/// Another list starts from the top. In either, the selected row is in view.
static void scrollToSelection() {
    if (scrolledList != model->listID()) scroll = 0;
    if (scrolledList != model->listID() || scrolledSelection != model->selection()) {
        const int index = model->selection();
        // The first app's row brings its title along.
        const float top = rowTop(index) - (index == model->firstAppIndex() ? layout::sectionTitleHeight : 0) - layout::listPadding;
        const float bottom = rowTop(index) + layout::rowHeight + layout::listPadding;
        if (top < scroll) scroll = top;
        else if (bottom > scroll + visibleListHeight()) scroll = bottom - visibleListHeight();
    }
    scrolledList = model->listID();
    scrolledSelection = model->selection();
    clampScroll();
}

// MARK: Text

static Com<IDWriteTextFormat> font(const wchar_t* family, float size, DWRITE_FONT_WEIGHT weight) {
    Com<IDWriteTextFormat> format;
    dwrite->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"", format.put());
    if (!format) return format;
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    return format;
}

static void createFonts() {
    // Windows 11 has a newer version of its font, with a cut for large text.
    Com<IDWriteFontCollection> installed;
    dwrite->GetSystemFontCollection(installed.put());
    UINT32 index = 0;
    BOOL exists = FALSE;
    if (installed) installed->FindFamilyName(L"Segoe UI Variable Text", &index, &exists);
    const wchar_t* family = exists ? L"Segoe UI Variable Text" : L"Segoe UI";
    searchFont = font(exists ? L"Segoe UI Variable Display" : family, 24, DWRITE_FONT_WEIGHT_NORMAL);
    titleFont = font(family, 14, DWRITE_FONT_WEIGHT_NORMAL);
    subtitleFont = font(family, 12, DWRITE_FONT_WEIGHT_NORMAL);
    sectionFont = font(family, 12, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    badgeFont = font(family, 12, DWRITE_FONT_WEIGHT_MEDIUM);
    messageFont = font(family, 14, DWRITE_FONT_WEIGHT_NORMAL);
    if (messageFont) messageFont->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
}

static Com<IDWriteTextLayout> layoutOf(const std::wstring& text, const Com<IDWriteTextFormat>& font, float width, float height) {
    Com<IDWriteTextLayout> result;
    if (font) dwrite->CreateTextLayout(text.c_str(), UINT32(text.size()), font.p, std::max(width, 0.f), height, result.put());
    return result;
}

static float widthOf(IDWriteTextLayout* text) {
    DWRITE_TEXT_METRICS metrics = {};
    if (text) text->GetMetrics(&metrics);
    return metrics.widthIncludingTrailingWhitespace;
}

/// Bolds the characters the query matched, which are counted in code points, and ends text that doesn't fit with "…".
static void decorate(IDWriteTextLayout* layout, const std::wstring& text, const std::set<int>& hits, IDWriteTextFormat* font) {
    int character = 0;
    for (size_t i = 0; i < text.size(); character++) {
        const UINT32 length = i + 1 < text.size() && IS_SURROGATE_PAIR(text[i], text[i + 1]) ? 2 : 1;
        if (hits.count(character)) layout->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, {UINT32(i), length});
        i += length;
    }
    Com<IDWriteInlineObject> ellipsis;
    dwrite->CreateEllipsisTrimmingSign(font, ellipsis.put());
    const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    layout->SetTrimming(&trimming, ellipsis.p);
}

// MARK: Drawing

static void setColor(Color color) { brush->SetColor(&color); }

static void draw(IDWriteTextLayout* text, float x, float y, Color color) {
    if (!text) return;
    setColor(color);
    target->DrawTextLayout({x, y}, text, brush.p, D2D1_DRAW_TEXT_OPTIONS(D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT));
}

static void fill(float x, float y, float width, float height, float radius, Color color) {
    setColor(color);
    const D2D1_ROUNDED_RECT shape{{x, y, x + width, y + height}, radius, radius};
    target->FillRoundedRectangle(&shape, brush.p);
}

/// A soft shadow for a card of this height, as its left end, one column of the middle, which is the same all along, and its
/// right end. It's worked out here because the system's own comes with a border on some versions of Windows.
struct Shadow {
    int end = 0;
    UINT32 width = 0, height = 0;
    std::vector<UINT32> pixels;
};

static const Shadow& shadow(int cardHeight) {
    static std::map<std::pair<int, float>, Shadow> known;
    if (known.size() > 40) known.clear();
    Shadow& shadow = known[{cardHeight, scale}];
    if (!shadow.pixels.empty()) return shadow;
    constexpr float opacity = 0.24f, softness = 13, drop = 9;
    const int margin = int(std::lround(layout::margin * scale)), end = margin + int(std::ceil((layout::cornerRadius + 3 * softness) * scale));
    const int width = 2 * end + 1, height = cardHeight + 2 * margin;
    const float radius = layout::cornerRadius * scale;
    std::vector<float> mask(size_t(width) * height), row(size_t(std::max(width, height)));
    for (int y = 0; y < height; y++)
        for (int x = 0; x < width; x++) {
            // How far outside the card's rounded outline this pixel is.
            const float px = float(x) + 0.5f, py = float(y) + 0.5f - drop * scale;
            const float dx = std::max({float(margin) + radius - px, px - (float(width - margin) - radius), 0.f});
            const float dy = std::max({float(margin) + radius - py, py - (float(height - margin) - radius), 0.f});
            mask[size_t(y) * width + x] = std::clamp(radius + 0.5f - std::hypot(dx, dy), 0.f, 1.f);
        }
    // Three box blurs one after the other look like a Gaussian one.
    const int reach = std::max(1, int(std::lround(softness * scale * 0.94f)));
    auto blur = [&](size_t start, int step, int count) {
        float sum = 0;
        auto at = [&](int i) { return i >= 0 && i < count ? mask[start + size_t(i) * step] : 0; };
        for (int i = -reach; i <= reach; i++) sum += at(i);
        for (int i = 0; i < count; i++) {
            row[i] = sum / float(2 * reach + 1);
            sum += at(i + reach + 1) - at(i - reach);
        }
        for (int i = 0; i < count; i++) mask[start + size_t(i) * step] = row[i];
    };
    for (int pass = 0; pass < 3; pass++) {
        for (int y = 0; y < height; y++) blur(size_t(y) * width, 1, width);
        for (int x = 0; x < width; x++) blur(size_t(x), width, height);
    }
    shadow.end = end;
    shadow.width = UINT32(width), shadow.height = UINT32(height);
    shadow.pixels.resize(mask.size());
    for (size_t i = 0; i < mask.size(); i++) shadow.pixels[i] = UINT32(std::lround(mask[i] * opacity * 255)) << 24;
    return shadow;
}

static Com<ID2D1Bitmap> bitmap(UINT32 width, UINT32 height, const std::vector<UINT32>& pixels) {
    Com<ID2D1Bitmap> result;
    const D2D1_BITMAP_PROPERTIES properties{{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED}, 96, 96};
    target->CreateBitmap({width, height}, pixels.data(), width * 4, &properties, result.put());
    return result;
}

static void drawShadow(int width, int cardHeight) {
    const Shadow& image = shadow(cardHeight);
    Com<ID2D1Bitmap> pixels = bitmap(image.width, image.height, image.pixels);
    if (!pixels) return;
    const float end = float(image.end), height = float(image.height), right = float(width);
    auto part = [&](float from, float to, float sourceFrom, float sourceTo) {
        const D2D1_RECT_F place{from, 0, to, height}, source{sourceFrom, 0, sourceTo, height};
        target->DrawBitmap(pixels.p, &place, 1, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &source);
    };
    target->SetDpi(96, 96); // in pixels, so the parts meet
    part(0, end, 0, end);
    part(end, right - end, end, end + 1);
    part(right - end, right, end + 1, 2 * end + 1);
    target->SetDpi(96 * scale, 96 * scale);
}

/// The field itself is an ordinary edit control, for typing, input methods, the clipboard and undo. It can't show up in a
/// window drawn this way, so its text, selection and caret are drawn here.
static std::wstring fieldText() {
    std::wstring text(size_t(GetWindowTextLengthW(field)) + 1, L'\0');
    text.resize(size_t(GetWindowTextW(field, text.data(), int(text.size()))));
    return text;
}

static float textX(IDWriteTextLayout* text, UINT32 position) {
    float x = 0, y = 0;
    DWRITE_HIT_TEST_METRICS metrics;
    if (text) text->HitTestTextPosition(position, FALSE, &x, &y, &metrics);
    return x;
}

static UINT32 caretPosition(DWORD& from, DWORD& to) {
    SendMessageW(field, EM_GETSEL, WPARAM(&from), LPARAM(&to));
    if (from == to) return to;
    // The caret is at the end that moves, which the control only tells by where its own caret is.
    POINT point = {};
    GetCaretPos(&point);
    const DWORD at = LOWORD(SendMessageW(field, EM_CHARFROMPOS, 0, MAKELPARAM(point.x, point.y)));
    return at <= from ? from : to;
}

/// How far a long query is scrolled to keep the caret in view.
static float fieldOffset(IDWriteTextLayout* text, UINT32 caret) {
    const float room = layout::searchRight - layout::searchLeft - 2, x = textX(text, caret);
    return std::max(0.f, x - room);
}

static void drawSearch(float left, float top) {
    // A magnifying glass.
    setColor(faded(colors.text, colors.detail));
    const D2D1_ELLIPSE glass{{left + 29, top + 26}, 7.2f, 7.2f};
    target->DrawEllipse(&glass, brush.p, 2.1f);
    target->DrawLine({left + 34.4f, top + 31.4f}, {left + 39.6f, top + 36.6f}, brush.p, 2.4f);

    const std::wstring text = fieldText();
    const float x = left + layout::searchLeft, width = layout::searchRight - layout::searchLeft;
    auto shaped = layoutOf(text, searchFont, 100'000, layout::searchHeight);
    DWORD from = 0, to = 0;
    const UINT32 caret = caretPosition(from, to);
    const float offset = fieldOffset(shaped.p, caret);
    const D2D1_RECT_F clip{x - 1, top, x + width, top + layout::searchHeight};
    target->PushAxisAlignedClip(&clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    if (from != to) {
        const float start = textX(shaped.p, from), end = textX(shaped.p, to);
        fill(x + start - offset, top + 13, end - start, 30, 3, faded(colors.selection, 0.35f));
    }
    if (text.empty()) draw(layoutOf(L"Switch to window", searchFont, width, layout::searchHeight).p, x, top - 1, faded(colors.text, colors.placeholder));
    else draw(shaped.p, x - offset, top - 1, colors.text);
    if (caretIsOn) fill(x + textX(shaped.p, caret) - offset - 0.5f, top + 14, 1.8f, 28, 0.9f, colors.selection);
    target->PopAxisAlignedClip();
}

/// A pin, as an outline of straight lines: head, neck, plate and needle.
static void drawPin(float x, float y, Color color) {
    fill(x + 1.5f, y, 7, 1.8f, 0.9f, color);
    fill(x + 2.7f, y + 1, 4.6f, 5.2f, 0.6f, color);
    fill(x, y + 5.6f, 10, 1.8f, 0.9f, color);
    fill(x + 4.4f, y + 7, 1.2f, 5, 0.6f, color);
}

static void drawRow(int index, float left, float top) {
    const Row& row = model->results()[index];
    const bool isSelected = index == model->selection();
    const Color text = isSelected ? colors.selectedText : colors.text;
    const Color detail = isSelected ? text : faded(text, colors.detail);
    const float width = layout::width - 2 * layout::listPadding, middle = top + layout::rowHeight / 2;
    if (isSelected) fill(left, top, width, layout::rowHeight, 10, colors.selection);

    const std::wstring app = row.kind == Row::Kind::App ? row.app->key : row.appKey();
    const int iconSize = int(std::lround(30 * scale));
    if (const apps::Icon* icon = apps::icon(app, iconSize)) {
        // In the middle of its place, on whole pixels, so it stays sharp.
        const float ratio = std::min(1.f, float(iconSize) / float(std::max(icon->width, icon->height)));
        const float w = float(icon->width) * ratio / scale, h = float(icon->height) * ratio / scale;
        auto whole = [](float value) { return std::round(value * scale) / scale; };
        const float x = whole(left + 10 + (30 - w) / 2), y = whole(middle - h / 2);
        const D2D1_RECT_F place{x, y, x + w, y + h};
        if (auto pixels = bitmap(icon->width, icon->height, icon->pixels)) target->DrawBitmap(pixels.p, &place, 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, nullptr);
    }

    // From the right: number, pin and badge. The title gets what's left.
    float right = left + width - 10;
    if (const int number = model->numberOfRow(index, showsNumbers)) {
        auto label = layoutOf(Shortcut::modifierNames(numbersModifier) + std::to_wstring(number), badgeFont, 100, layout::rowHeight);
        right -= widthOf(label.p);
        draw(label.p, right, top, detail);
        right -= 12;
    }
    if (row.isPinned) {
        right -= 10;
        drawPin(right, middle - 6, detail);
        right -= 12;
    }
    if (!row.badge.empty()) {
        auto label = layoutOf(row.badge, badgeFont, 200, layout::rowHeight);
        const float labelWidth = widthOf(label.p);
        right -= labelWidth + 14;
        fill(right, middle - 9.5f, labelWidth + 14, 19, 9.5f, isSelected ? colors.selectedBadge : colors.badge);
        draw(label.p, right + 7, top - 0.5f, detail);
        right -= 12;
    }
    const float x = left + 52, room = right - x;
    if (auto title = layoutOf(row.title, titleFont, room, 20)) {
        decorate(title.p, row.title, row.titleHits, titleFont.p);
        draw(title.p, x, top + 5, text);
    }
    if (auto subtitle = layoutOf(row.subtitle, subtitleFont, room, 16)) {
        decorate(subtitle.p, row.subtitle, row.subtitleHits, subtitleFont.p);
        draw(subtitle.p, x, top + 24, detail);
    }
}

static void drawList(float left, float top, float height) {
    // Rows that are scrolled halfway in follow the card's round corners.
    Com<ID2D1RoundedRectangleGeometry> outline;
    const D2D1_ROUNDED_RECT card{{left, top - 200, left + layout::width, top + height}, layout::cornerRadius, layout::cornerRadius};
    d2d->CreateRoundedRectangleGeometry(&card, outline.put());
    D2D1_LAYER_PARAMETERS parameters = {{left, top, left + layout::width, top + height}, outline.p, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                        {1, 0, 0, 1, 0, 0}, 1, nullptr, D2D1_LAYER_OPTIONS_NONE};
    Com<ID2D1Layer> layer;
    target->CreateLayer(nullptr, layer.put());
    target->PushAxisAlignedClip(&parameters.contentBounds, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    target->PushLayer(&parameters, layer.p);
    const int count = int(model->results().size());
    for (int i = 0; i < count; i++) {
        const float y = top + rowTop(i) - scroll;
        if (i == model->firstAppIndex() && y > top && y - layout::sectionTitleHeight < top + height) {
            auto title = layoutOf(L"Applications", sectionFont, 300, 16);
            draw(title.p, left + layout::listPadding + 10, y - 21, faded(colors.text, colors.detail));
        }
        if (y + layout::rowHeight > top && y < top + height) drawRow(i, left + layout::listPadding, y);
    }
    target->PopLayer();
    target->PopAxisAlignedClip();
}

static bool prepareCanvas(SIZE size) {
    if (!canvas) canvas = CreateCompatibleDC(nullptr);
    if (size.cx > canvasSize.cx || size.cy > canvasSize.cy) {
        BITMAPINFO format = {};
        format.bmiHeader = {sizeof(BITMAPINFOHEADER), size.cx, -size.cy, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
        void* bits = nullptr;
        HBITMAP bitmap = CreateDIBSection(nullptr, &format, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bitmap) return false;
        SelectObject(canvas, bitmap);
        if (canvasBitmap) DeleteObject(canvasBitmap);
        canvasBitmap = bitmap;
        canvasSize = size;
    }
    if (!target) {
        // Drawn in memory, not on the graphics card, whose driver could be reset at any time.
        const D2D1_RENDER_TARGET_PROPERTIES properties{D2D1_RENDER_TARGET_TYPE_SOFTWARE, {DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED},
                                                       96, 96, D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT};
        if (FAILED(d2d->CreateDCRenderTarget(&properties, target.put()))) return false;
        const Color black{0, 0, 0, 1};
        target->CreateSolidColorBrush(&black, nullptr, brush.put());
        target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE); // coloured edges need a background that's known
    }
    const RECT frame{0, 0, size.cx, size.cy};
    return brush && SUCCEEDED(target->BindDC(canvas, &frame));
}

#ifdef DEMO
/// Saves what's given to Windows, with its transparency, for pictures of the panel.
static void savePicture(SIZE size) {
    wchar_t path[MAX_PATH + 32] = {};
    GetTempPathW(MAX_PATH, path);
    wcscat(path, L"LightswitchDemo.bmp");
    std::vector<UINT32> pixels(size_t(size.cx) * size_t(size.cy));
    BITMAPV5HEADER header = {};
    header.bV5Size = sizeof header, header.bV5Width = size.cx, header.bV5Height = -size.cy, header.bV5Planes = 1, header.bV5BitCount = 32;
    header.bV5Compression = BI_BITFIELDS;
    header.bV5RedMask = 0xFF0000, header.bV5GreenMask = 0xFF00, header.bV5BlueMask = 0xFF, header.bV5AlphaMask = 0xFF000000;
    DIBSECTION canvas = {};
    GetObjectW(canvasBitmap, sizeof canvas, &canvas);
    for (LONG y = 0; y < size.cy; y++)
        memcpy(&pixels[size_t(y) * size_t(size.cx)], static_cast<BYTE*>(canvas.dsBm.bmBits) + y * canvas.dsBm.bmWidthBytes, size_t(size.cx) * 4);
    if (FILE* file = _wfopen(path, L"wb")) {
        BITMAPFILEHEADER start = {};
        start.bfType = 0x4D42, start.bfOffBits = sizeof start + sizeof header, start.bfSize = DWORD(start.bfOffBits + pixels.size() * 4);
        fwrite(&start, sizeof start, 1, file);
        fwrite(&header, sizeof header, 1, file);
        fwrite(pixels.data(), 4, pixels.size(), file);
        fclose(file);
    }
}
#endif

/// Gives what's drawn to Windows in one go with its size and place, so no in-between state can show.
static void present(BYTE opacity) {
    const int margin = int(std::lround(layout::margin * scale));
    POINT place{cardOrigin.x - margin, cardOrigin.y - margin}, source{0, 0};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, opacity, AC_SRC_ALPHA};
    UpdateLayeredWindow(window, nullptr, &place, &drawnSize, canvas, &source, 0, &blend, ULW_ALPHA);
}

static void drawNow() {
    isDrawPending = false;
    if (!isShown || isFaded) return;
    scrollToSelection();
    const float height = cardHeight();
    const int margin = int(std::lround(layout::margin * scale)), cardPixels = int(std::lround(height * scale));
    SIZE size{int(std::lround(layout::width * scale)) + 2 * margin, cardPixels + 2 * margin};
    if (!prepareCanvas(size)) return;

    target->BeginDraw();
    const Color clear{0, 0, 0, 0};
    target->Clear(&clear);
    drawShadow(size.cx, cardPixels);
    const float left = float(margin) / scale, top = left;
    fill(left, top, layout::width, height, layout::cornerRadius, colors.card);
    drawSearch(left, top);
    if (height > layout::searchHeight) {
        fill(left, top + layout::searchHeight, layout::width, 1, 0, colors.separator);
        const float listTop = top + layout::searchHeight + 1;
        if (!model->results().empty()) drawList(left, listTop, visibleListHeight());
        else draw(layoutOf(model->noMatches(), messageFont, layout::width, layout::rowHeight).p, left, listTop, faded(colors.text, colors.detail));
    }
    if (colors.edge.a > 0) {
        setColor(colors.edge);
        const D2D1_ROUNDED_RECT edge{{left + 0.5f, top + 0.5f, left + layout::width - 0.5f, top + height - 0.5f}, layout::cornerRadius - 0.5f, layout::cornerRadius - 0.5f};
        target->DrawRoundedRectangle(&edge, brush.p, 1);
    }
    if (target->EndDraw() != S_OK) { // start over next time
        brush = {};
        target = {};
    }
    GdiFlush();
#ifdef DEMO
    savePicture(size);
#endif
    drawnSize = size;
    present(255);
}

// MARK: Screen readers

/// Has the screen reader say which row is selected, if that changed. The keyboard stays in the search field, so it wouldn't by
/// itself.
static void announce() {
    if (!isShown || !UiaClientsAreListening()) return;
    const auto& results = model->results();
    const std::wstring text = !results.empty() ? results[model->selection()].spokenLabel() : model->query().empty() ? L"" : model->noMatches();
    if (text == announced) return;
    announced = text;
    // Windows 10 before 1709 doesn't have this.
    using Raise = HRESULT(WINAPI*)(IRawElementProviderSimple*, int, int, BSTR, BSTR);
    static const Raise raise = reinterpret_cast<Raise>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"uiautomationcore.dll"), "UiaRaiseNotificationEvent")));
    Com<IRawElementProviderSimple> provider;
    if (text.empty() || !raise || FAILED(UiaHostProviderFromHwnd(field, provider.put())) || !provider) return;
    BSTR spoken = SysAllocString(text.c_str()), id = SysAllocString(L"selection");
    raise(provider.p, 4 /* other */, 3 /* only the most recent one */, spoken, id);
    SysFreeString(spoken);
    SysFreeString(id);
}

// MARK: Keyboard

/// The modifiers that are down at this moment, also if they were pressed before the panel had the keyboard.
static UINT pressedModifiers() {
    auto pressed = [](int key, UINT flag) { return GetAsyncKeyState(key) < 0 ? flag : 0; };
    return pressed(VK_CONTROL, MOD_CONTROL) | pressed(VK_MENU, MOD_ALT) | pressed(VK_SHIFT, MOD_SHIFT);
}

static void modifierChanged() {
    const UINT held = pressedModifiers();
    if (held == MOD_ALT || held == MOD_CONTROL) {
        // They wait a moment, so they don't flash up when Alt is still down from the shortcut that opened the panel.
        if (!showsNumbers) SetTimer(window, numbersTimer, 400, nullptr);
        return;
    }
    KillTimer(window, numbersTimer);
    if (showsNumbers) {
        showsNumbers = false;
        invalidate();
    }
}

static void deleteWord() {
    DWORD from = 0, to = 0;
    SendMessageW(field, EM_GETSEL, WPARAM(&from), LPARAM(&to));
    const std::wstring text = fieldText();
    if (from == to) {
        while (from > 0 && iswspace(text[from - 1])) from--;
        while (from > 0 && !iswspace(text[from - 1])) from--;
        SendMessageW(field, EM_SETSEL, from, to);
    }
    SendMessageW(field, EM_REPLACESEL, TRUE, LPARAM(L""));
}

/// Whether the key was one of the panel's rather than the field's. With Alt too: it can still be down from Alt+Space.
static bool handleKey(UINT key, UINT held, bool isRepeat) {
    switch (key) {
    case VK_DOWN: model->move(1); return true;
    case VK_UP: model->move(-1); return true;
    case VK_TAB: model->move(held & MOD_SHIFT ? -1 : 1); return true;
    case VK_RETURN: if (!isRepeat) model->confirm(); return true;
    case VK_ESCAPE: if (!isRepeat) model->cancel(); return true;
    }
    if (held == MOD_CONTROL && key == 'A') return SendMessageW(field, EM_SETSEL, 0, -1), invalidate(), true;
    if (held == MOD_CONTROL && key == VK_BACK) return deleteWord(), true;
    // Either one: the thumb is on Alt already, and Ctrl is what other apps use. Not both, which is how AltGr types "@".
    if (held != MOD_CONTROL && held != MOD_ALT) return false;
    if (key >= '1' && key <= '9') {
        if (!isRepeat) model->pick(int(key - '0'));
        return true;
    }
    switch (key) {
    case 'J': model->move(1); return true;
    case 'K': model->move(-1); return true;
    case 'P': case 'W': case 'M': case 'H': case 'Q': break;
    default: return false;
    }
    // Someone who starts typing "word" before letting go of the shortcut mustn't close a window.
    // Going by when the key was pressed, which can be a while before it gets here.
    if (held & lightswitch::shortcut().modifiers && LONG(DWORD(GetMessageTime()) - shownAt) < 400) return false;
    // Holding the keys down doesn't go on to close or pin whatever's selected next.
    if (isRepeat) return true;
    if (key == 'P') model->togglePin();
    if (key == 'W') model->closeSelected();
    if (key == 'M') model->minimizeSelected();
    if (key == 'H') model->minimizeSelectedApp();
    if (key == 'Q') model->quitSelected();
    return true;
}

static LRESULT CALLBACK fieldProcedure(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR) {
    // On its way out, or waiting for a tab.
    if ((!isShown || isFaded) && message >= WM_KEYFIRST && message <= WM_KEYLAST) return 0;
    switch (message) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        if (wParam == VK_CONTROL || wParam == VK_MENU || wParam == VK_SHIFT) modifierChanged();
        const UINT held = Shortcut::heldModifiers();
        // The message says whether Alt is down. With Ctrl it may not, and that's AltGr, which mustn't count as Ctrl.
        if (handleKey(UINT(wParam), (held & MOD_CONTROL ? held : held & ~MOD_ALT) | (lParam & (1 << 29) ? MOD_ALT : 0), lParam & (1 << 30))) {
            // The character it makes is on its way already.
            MSG character;
            PeekMessageW(&character, hwnd, WM_CHAR, WM_DEADCHAR, PM_REMOVE);
            PeekMessageW(&character, hwnd, WM_SYSCHAR, WM_SYSDEADCHAR, PM_REMOVE);
            return 0;
        }
        break;
    }
    case WM_KEYUP:
    case WM_SYSKEYUP:
        modifierChanged();
        if (wParam == VK_MENU) return 0; // it would go on to open the window's menu
        break;
    case WM_SYSCHAR:
        // Someone who types before letting go of Alt.
        if (wParam > L' ') SendMessageW(hwnd, WM_CHAR, wParam, lParam);
        return 0;
    case WM_CHAR:
        // Shortcuts the field doesn't have, which it would beep at.
        if (wParam < L' ' && wParam != 3 && wParam != 8 && wParam != 22 && wParam != 24 && wParam != 26) return 0;
        break;
    }
    const LRESULT result = DefSubclassProc(hwnd, message, wParam, lParam);
    if (message == WM_KEYDOWN || message == WM_CHAR || message == EM_SETSEL || message == WM_UNDO || message == WM_PASTE
        || message == WM_LBUTTONDOWN || message == WM_LBUTTONDBLCLK || (message == WM_MOUSEMOVE && wParam & MK_LBUTTON)) {
        // Show the caret at once where it moved.
        caretIsOn = true;
        if (isShown && GetCaretBlinkTime() != INFINITE) SetTimer(window, caretTimer, GetCaretBlinkTime(), nullptr);
        invalidate();
    }
    return result;
}

// MARK: Mouse

/// The row at a point of the window, in units from the card's corner, or -1.
static int rowAt(float x, float y) {
    y -= layout::searchHeight + 1;
    if (x < layout::listPadding || x > layout::width - layout::listPadding || y < 0 || y >= visibleListHeight()) return -1;
    for (int i = 0; i < int(model->results().size()); i++)
        if (y + scroll >= rowTop(i) && y + scroll < rowTop(i) + layout::rowHeight) return i;
    return -1;
}

static D2D1_POINT_2F cardPoint(LPARAM lParam) {
    return {float(GET_X_LPARAM(lParam)) / scale - layout::margin, float(GET_Y_LPARAM(lParam)) / scale - layout::margin};
}

static bool isInCard(D2D1_POINT_2F point) { return point.x >= 0 && point.y >= 0 && point.x < layout::width && point.y < cardHeight(); }

static DWORD fieldPosition(float x) {
    auto shaped = layoutOf(fieldText(), searchFont, 100'000, layout::searchHeight);
    DWORD from = 0, to = 0;
    const UINT32 caret = caretPosition(from, to);
    BOOL isTrailing = FALSE, isInside = FALSE;
    DWRITE_HIT_TEST_METRICS metrics = {};
    if (shaped) shaped->HitTestPoint(x - layout::searchLeft + fieldOffset(shaped.p, caret), 10, &isTrailing, &isInside, &metrics);
    return metrics.textPosition + (isTrailing ? metrics.length : 0);
}

// MARK: The window

static LRESULT CALLBACK procedure(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    static DWORD selectionStart;
    switch (message) {
    case drawMessage:
        drawNow();
        announce();
        return 0;
    case WM_COMMAND:
        if (HIWORD(wParam) == EN_CHANGE && !isSettingText) model->setQuery(fieldText());
        return 0;
    case WM_TIMER:
        if (wParam == hideTimer) return SendMessageW(hwnd, hideMessage, 0, 0);
        if (wParam == caretTimer) caretIsOn = !caretIsOn;
        if (wParam == numbersTimer) {
            KillTimer(hwnd, numbersTimer);
            showsNumbers = true;
            numbersModifier = pressedModifiers() == MOD_CONTROL ? MOD_CONTROL : MOD_ALT;
        }
        invalidate();
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE) {
            hide(false); // clicking anywhere else dismisses it, like Spotlight
            PostMessageW(hwnd, hideMessage, 0, 0);
        } else {
            SetFocus(field);
        }
        return 0;
    case hideMessage:
        KillTimer(hwnd, hideTimer);
        if (!isShown) ShowWindow(hwnd, SW_HIDE);
        return 0;
    case WM_SETFOCUS:
        SetFocus(field);
        return 0;
    case WM_LBUTTONDOWN: {
        const D2D1_POINT_2F point = cardPoint(lParam);
        if (!isInCard(point)) {
            hide(true); // the shadow
        } else if (point.y < layout::searchHeight) {
            selectionStart = fieldPosition(point.x);
            SendMessageW(field, EM_SETSEL, selectionStart, selectionStart);
            isSelectingText = true;
            SetCapture(hwnd);
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (isSelectingText) SendMessageW(field, EM_SETSEL, selectionStart, fieldPosition(cardPoint(lParam).x));
        return 0;
    case WM_LBUTTONUP: {
        if (isSelectingText) {
            isSelectingText = false;
            ReleaseCapture();
            return 0;
        }
        const D2D1_POINT_2F point = cardPoint(lParam);
        const int row = rowAt(point.x, point.y);
        if (row < 0) return 0;
        model->select(row);
        model->confirm();
        return 0;
    }
    case WM_MOUSEWHEEL: {
        UINT lines = 3;
        SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
        scroll -= float(GET_WHEEL_DELTA_WPARAM(wParam)) / WHEEL_DELTA * float(std::min(lines, 10u)) * layout::rowHeight / 2;
        clampScroll();
        invalidate();
        return 0;
    }
    case WM_SETCURSOR: {
        POINT point;
        GetCursorPos(&point);
        ScreenToClient(hwnd, &point);
        const D2D1_POINT_2F place = cardPoint(MAKELPARAM(point.x, point.y));
        const bool isText = isInCard(place) && place.y < layout::searchHeight && place.x > layout::searchLeft - 8;
        SetCursor(LoadCursorW(nullptr, isText ? IDC_IBEAM : IDC_ARROW));
        return TRUE;
    }
    case WM_SYSCOMMAND:
        if ((wParam & 0xFFF0) == SC_KEYMENU) return 0; // Alt on its own would open a menu there isn't
        if ((wParam & 0xFFF0) == SC_CLOSE) return hide(true), 0;
        break;
    case WM_CLOSE:
        return hide(true), 0;
    case WM_DPICHANGED:
        return 0; // it's drawn for the screen it opens on
    case WM_DISPLAYCHANGE:
        hide(false); // the screen it's on may have gone or changed size
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void create(Model& its) {
    model = &its;
    model->onChange = [] {
        // Esc clears the query.
        if (fieldText() != model->query()) {
            isSettingText = true;
            SetWindowTextW(field, model->query().c_str());
            SendMessageW(field, EM_SETSEL, WPARAM(model->query().size()), LPARAM(model->query().size()));
            isSettingText = false;
        }
        invalidate();
    };
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), nullptr, d2d.putVoid());
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dwrite.put()));
    createFonts();

    WNDCLASSEXW type = {};
    type.cbSize = sizeof type;
    type.lpfnWndProc = procedure;
    type.hInstance = instance;
    type.lpszClassName = L"LightswitchPanel";
    RegisterClassExW(&type);
    window = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, type.lpszClassName, L"Lightswitch", WS_POPUP,
                             0, 0, 100, 100, nullptr, nullptr, instance, nullptr);
    // Screen readers take the label in front of a field as its name.
    CreateWindowExW(0, L"STATIC", L"Switch to window", WS_CHILD | WS_VISIBLE, 0, 0, 0, 0, window, nullptr, instance, nullptr);
    field = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0, 0, 10, 10, window, nullptr, instance, nullptr);
    SetWindowSubclass(field, fieldProcedure, 1, 0);
    // Once out of sight, which loads the fonts and all that, so the first time it opens isn't slower than the others.
    readColors();
    isShown = true;
    drawNow();
    isShown = false;
}

bool isVisible() { return isShown; }

void invalidate() {
    if (!isShown || isDrawPending) return;
    // Once for everything that changes in one go.
    isDrawPending = PostMessageW(window, drawMessage, 0, 0);
}

void show() {
    if (isShown) return;
    before = GetForegroundWindow();
    POINT mouse;
    GetCursorPos(&mouse);
    MONITORINFO screen = {};
    screen.cbSize = sizeof screen;
    const HMONITOR monitor = MonitorFromPoint(mouse, MONITOR_DEFAULTTONEAREST);
    GetMonitorInfoW(monitor, &screen);
    UINT dpi = 96, sameDPI = 96;
    GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpi, &sameDPI);
    scale = float(dpi) / 96;
    const int width = screen.rcWork.right - screen.rcWork.left, height = screen.rcWork.bottom - screen.rcWork.top;
    cardOrigin = {screen.rcWork.left + (width - int(std::lround(layout::width * scale))) / 2, screen.rcWork.top + int(float(height) * 0.22f)};
    const float room = float(height) * 0.78f / scale - layout::searchHeight - 1 - layout::listPadding * 2 - layout::sectionTitleHeight;
    layout::maxVisibleRows = std::clamp(int(room / layout::rowHeight), 1, 8);
    readColors();

    // Where input methods put their suggestions, and the size of text they expect.
    auto pixels = [](float value) { return int(std::lround(value * scale)); };
    static HFONT fieldFont;
    HFONT font = CreateFontW(-pixels(24), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, 0, 0, L"Segoe UI");
    SendMessageW(field, WM_SETFONT, WPARAM(font), FALSE);
    if (fieldFont) DeleteObject(fieldFont);
    fieldFont = font;
    MoveWindow(field, pixels(layout::margin + layout::searchLeft), pixels(layout::margin + 12), pixels(layout::searchRight - layout::searchLeft), pixels(32), FALSE);

    isShown = caretIsOn = true;
    shownAt = GetTickCount();
    isFaded = showsNumbers = false;
    scrolledList = -1;
    announced.clear();
    drawNow(); // before it's on screen
    ShowWindow(window, SW_SHOW);
    if (!SetForegroundWindow(window)) SwitchToThisWindow(window, FALSE);
    SetFocus(field);
    modifierChanged();
    if (GetCaretBlinkTime() != INFINITE) SetTimer(window, caretTimer, GetCaretBlinkTime(), nullptr);
}

void hide(bool returnsFocus) {
    if (!isShown) return;
    fadeOut();
    isShown = false;
    KillTimer(window, caretTimer);
    KillTimer(window, numbersTimer);
    if (isSelectingText) ReleaseCapture();
    isSelectingText = false;
    onHide();
    // While Lightswitch still is the active app, which is the one that may pass that on.
    if (returnsFocus && IsWindow(before) && IsWindowVisible(before) && !IsIconic(before)) SetForegroundWindow(before);
    // The window itself goes once another one is active. Hiding the active one would have Windows activate whichever it likes.
    // That takes a moment, or doesn't come if there's no other window.
    SetTimer(window, hideTimer, 300, nullptr);
}

void fadeOut() {
    if (!isShown) return;
    isFaded = true;
    present(0);
}
}

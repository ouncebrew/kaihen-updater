// SPDX-License-Identifier: GPL-2.0-only
#include "ui.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "../third_party/stb_truetype.h"
#pragma GCC diagnostic pop

typedef struct {
    int x, y, width, height;
} Rect;

typedef struct {
    uint32_t codepoint;
    int size;
    unsigned char* pixels; ///< Null for a space.
    int width, height, left, top;
    float advance;
} Glyph;

static const Rect MenuButtons[UI_MENU_BUTTONS] = {
    {190, 136, 900, 112}, {190, 272, 900, 112}, {190, 408, 900, 112}};
static const Rect Panel = {190, 170, 900, 340};
static const Rect OfferButtons[] = {{190, 540, 435, 72}, {655, 540, 435, 72}};
static const Rect FirstRow = {190, 164, 900, 84};
#define ROW_STEP 94
static const Rect CloseButton = {490, 540, 300, 72};

static stbtt_fontinfo g_text_font, g_symbol_font;
static Glyph g_glyphs[512];
static unsigned g_glyph_count;
static uint32_t* g_pixels;
static size_t g_stride;

static uint32_t mix(uint32_t under, uint32_t over, unsigned alpha) {
    uint32_t result = 0xff000000;
    for (int shift = 0; shift < 24; shift += 8) {
        const unsigned a = under >> shift & 255, b = over >> shift & 255;
        result |= ((a * (255 - alpha) + b * alpha + 127) / 255) << shift;
    }
    return result;
}

static void blend(int x, int y, uint32_t color, unsigned alpha) {
    if (x < 0 || y < 0 || x >= UI_WIDTH || y >= UI_HEIGHT || !alpha) return;
    uint32_t* pixel = &g_pixels[(size_t)y * g_stride + (size_t)x];
    *pixel = mix(*pixel, color, alpha);
}

//-----------------------------------------------------------------------------
// Text
//-----------------------------------------------------------------------------

static uint32_t nextCodepoint(const char** text) {
    const unsigned char* s = (const unsigned char*)*text;
    uint32_t value = *s;
    int extra = value >= 0xf0 ? 3 : value >= 0xe0 ? 2 : value >= 0xc0 ? 1 : 0;
    if (extra) value &= 0x3f >> extra;
    s++;
    for (; extra && (*s & 0xc0) == 0x80; extra--) value = value << 6 | (*s++ & 0x3f);
    *text = (const char*)s;
    return value;
}

static const Glyph* findGlyph(uint32_t codepoint, int size) {
    for (unsigned i = 0; i < g_glyph_count; i++)
        if (g_glyphs[i].codepoint == codepoint && g_glyphs[i].size == size) return &g_glyphs[i];
    if (g_glyph_count == sizeof(g_glyphs) / sizeof(g_glyphs[0])) return NULL;

    const stbtt_fontinfo* font = &g_text_font;
    if (!stbtt_FindGlyphIndex(font, (int)codepoint) &&
        stbtt_FindGlyphIndex(&g_symbol_font, (int)codepoint)) font = &g_symbol_font;
    const float scale = stbtt_ScaleForPixelHeight(font, (float)size);
    Glyph* glyph = &g_glyphs[g_glyph_count++];
    int advance = 0, bearing = 0;
    glyph->codepoint = codepoint;
    glyph->size = size;
    glyph->pixels = stbtt_GetCodepointBitmap(font, scale, scale, (int)codepoint, &glyph->width,
                                             &glyph->height, &glyph->left, &glyph->top);
    stbtt_GetCodepointHMetrics(font, (int)codepoint, &advance, &bearing);
    glyph->advance = (float)advance * scale;
    return glyph;
}

static float textWidth(const char* text, int size) {
    float width = 0;
    while (*text && *text != '\n') {
        const Glyph* glyph = findGlyph(nextCodepoint(&text), size);
        if (glyph) width += glyph->advance;
    }
    return width;
}

/// Draws one line. y is its baseline.
static void drawText(float x, int y, int size, uint32_t color, const char* text) {
    while (*text && *text != '\n') {
        const Glyph* glyph = findGlyph(nextCodepoint(&text), size);
        if (!glyph) continue;
        const int left = (int)lroundf(x) + glyph->left;
        for (int row = 0; glyph->pixels && row < glyph->height; row++)
            for (int column = 0; column < glyph->width; column++)
                blend(left + column, y + glyph->top + row, color,
                      glyph->pixels[row * glyph->width + column]);
        x += glyph->advance;
    }
}

static void drawCentered(int x, int y, int size, uint32_t color, const char* text) {
    drawText((float)x - textWidth(text, size) / 2, y, size, color, text);
}

/// Draws centered lines, broken at spaces to fit the width.
static void drawLines(int x, int y, int width, int size, uint32_t color, const char* text) {
    char line[256] = "";
    while (*text) {
        const size_t word = strcspn(text, " \n");
        char longer[sizeof(line)];
        const size_t used = strlen(line);
        if (used + word + 2 > sizeof(line)) return;
        memcpy(longer, line, used);
        size_t length = used;
        if (used) longer[length++] = ' ';
        memcpy(longer + length, text, word);
        longer[length + word] = '\0';
        if (used && textWidth(longer, size) > (float)width) {
            drawCentered(x, y, size, color, line);
            y += size * 3 / 2;
            memmove(longer, longer + length, word + 1);
        }
        strcpy(line, longer);
        text += word;
        if (*text == '\n' || !*text) {
            drawCentered(x, y, size, color, line);
            y += size * 3 / 2;
            line[0] = '\0';
        }
        if (*text) text++;
    }
}

//-----------------------------------------------------------------------------
// Shapes
//-----------------------------------------------------------------------------

/// The distance from a point to a rounded rectangle's edge: negative inside.
static float edgeDistance(Rect r, float radius, float x, float y) {
    const float half_width = (float)r.width / 2, half_height = (float)r.height / 2;
    const float dx = fabsf(x - (float)r.x - half_width) - half_width + radius;
    const float dy = fabsf(y - (float)r.y - half_height) - half_height + radius;
    const float ox = dx > 0 ? dx : 0, oy = dy > 0 ? dy : 0;
    const float inner = dx > dy ? dx : dy;
    return sqrtf(ox * ox + oy * oy) + (inner < 0 ? inner : 0) - radius;
}

static unsigned coverage(float distance) {
    return distance <= -0.5f ? 255 : distance >= 0.5f ? 0 : (unsigned)((0.5f - distance) * 255);
}

static void fillRect(Rect r, float radius, uint32_t color, unsigned alpha) {
    for (int y = r.y; y < r.y + r.height; y++)
        for (int x = r.x; x < r.x + r.width; x++) {
            const bool corner = (float)(x - r.x) < radius || (float)(r.x + r.width - x) <= radius;
            const unsigned part = corner
                ? coverage(edgeDistance(r, radius, (float)x + 0.5f, (float)y + 0.5f)) : 255;
            blend(x, y, color, alpha * part / 255);
        }
}

static void drawFrame(Rect r, float radius, float thickness, uint32_t color) {
    for (int y = r.y; y < r.y + r.height; y++) {
        const bool middle = y > r.y + 24 && y < r.y + r.height - 24;
        for (int x = r.x; x < r.x + r.width; x++) {
            if (middle && x == r.x + 8) x = r.x + r.width - 8;
            const float distance = edgeDistance(r, radius, (float)x + 0.5f, (float)y + 0.5f);
            blend(x, y, color, coverage(fabsf(distance + thickness / 2) - thickness / 2));
        }
    }
}

static void drawCard(Rect r, bool selected) {
    fillRect(r, 12, UI_CARD, 255);
    drawFrame(r, 12, selected ? 4 : 2, selected ? UI_BLUE : UI_LINE);
}

//-----------------------------------------------------------------------------
// Screens
//-----------------------------------------------------------------------------

bool uiInitialize(const void* text_font, const void* symbol_font) {
    const unsigned char* text = text_font;
    const unsigned char* symbols = symbol_font;
    if (!stbtt_InitFont(&g_text_font, text, stbtt_GetFontOffsetForIndex(text, 0)) ||
        !stbtt_InitFont(&g_symbol_font, symbols, stbtt_GetFontOffsetForIndex(symbols, 0)))
        return false;
    return true;
}

static void drawButton(Rect r, bool selected, int size, const char* title) {
    drawCard(r, selected);
    drawCentered(r.x + r.width / 2, r.y + r.height / 2 + size * 3 / 10, size, UI_TEXT, title);
}

/// Draws one line, cut off with dots where it gets too wide.
static void drawShortened(float x, int y, int width, int size, uint32_t color, const char* text) {
    char line[256 + 3];
    size_t length = strlen(text);
    if (length > 255) length = 255;
    memcpy(line, text, length);
    line[length] = '\0';
    while (length && textWidth(line, size) > (float)width) {
        // Not inside a character.
        do length--;
        while (length && ((unsigned char)text[length] & 0xc0) == 0x80);
        strcpy(line + length, "...");
    }
    drawText(x, y, size, color, line);
}

static Rect rowRect(unsigned place) {
    Rect r = FirstRow;
    r.y += (int)place * ROW_STEP;
    return r;
}

static void drawList(const UiView* view) {
    drawCentered(UI_WIDTH / 2, 144, 28, UI_TEXT, view->title);
    for (unsigned i = 0; i < UI_LIST_ROWS && view->first_row + i < view->row_count; i++) {
        const UiRow* row = &view->rows[view->first_row + i];
        const Rect r = rowRect(i);
        drawCard(r, view->first_row + i == view->selected);
        drawText((float)r.x + 28, r.y + 37, 29, UI_TEXT, row->title);
        drawText((float)r.x + 48 + textWidth(row->title, 29), r.y + 37, 24, UI_GREEN, row->mark);
        drawText((float)(r.x + r.width - 28) - textWidth(row->note, 22), r.y + 37, 22, UI_SOFT,
                 row->note);
        drawShortened((float)r.x + 28, r.y + 68, r.width - 56, 21, UI_SOFT, row->text);
    }
    if (view->row_count <= UI_LIST_ROWS) return;
    const int height = (UI_LIST_ROWS - 1) * ROW_STEP + FirstRow.height;
    Rect bar = {FirstRow.x + FirstRow.width + 20, FirstRow.y, 8, height};
    fillRect(bar, 4, UI_LINE, 255);
    bar.y += height * (int)view->first_row / (int)view->row_count;
    bar.height = height * UI_LIST_ROWS / (int)view->row_count;
    fillRect(bar, 4, UI_SOFT, 255);
}

static void drawProgress(const UiView* view) {
    const Rect track = {Panel.x + 60, Panel.y + 252, Panel.width - 120, 14};
    fillRect(track, 7, UI_LINE, 255);
    Rect bar = track;
    if (view->fraction >= 0) {
        bar.width = (int)((float)track.width * (view->fraction > 1 ? 1 : view->fraction));
    } else {
        bar.width = track.width / 4;
        bar.x += (int)((sin(view->seconds * 2.2) + 1) / 2 * (track.width - bar.width));
    }
    if (bar.width >= 14) fillRect(bar, 7, UI_BLUE, 255);
}

void uiDraw(uint32_t* pixels, size_t stride, const UiView* view) {
    g_pixels = pixels;
    g_stride = stride;
    for (size_t y = 0; y < UI_HEIGHT; y++)
        for (size_t x = 0; x < UI_WIDTH; x++) pixels[y * stride + x] = UI_BACKGROUND;

    const int center = UI_WIDTH / 2;
    drawText(60, 74, 40, UI_TEXT, "KaiHEN Updater");
    char version[96] = "kaiHEN ";
    strncat(version, view->installed, sizeof(version) - strlen(version) - 1);
    drawText(UI_WIDTH - 60 - textWidth(version, 24), 72, 24, UI_SOFT, version);
    fillRect((Rect){40, 104, UI_WIDTH - 80, 2}, 0, UI_LINE, 255);
    fillRect((Rect){40, 646, UI_WIDTH - 80, 2}, 0, UI_LINE, 255);

    const char* hint = "";
    switch (view->screen) {
    case UiScreen_Menu:
        drawButton(MenuButtons[0], view->selected == 0, 36, "Check for update");
        drawButton(MenuButtons[1], view->selected == 1, 36, "Install from release zip");
        drawCard(MenuButtons[2], view->selected == 2);
        drawCentered(center, MenuButtons[2].y + 52, 36, UI_TEXT, "Reload kaiHEN");
        drawCentered(center, MenuButtons[2].y + 88, 23, UI_SOFT,
                     "Run this if you manually replaced kaiHEN's files.");
        drawCentered(center, MenuButtons[2].y + MenuButtons[2].height + 42, 23, UI_SOFT,
                     "This reloads all plugins: any running plugin process will be restarted.");
        hint = "\xee\x83\xa0 Select    \xee\x83\xaf Exit";
        break;
    case UiScreen_Busy:
        drawCard(Panel, false);
        drawCentered(center, Panel.y + 80, 38, UI_TEXT, view->title);
        drawLines(center, Panel.y + 150, Panel.width - 100, 25, UI_SOFT, view->text);
        drawProgress(view);
        hint = view->locked ? "Please wait. Do not turn off the console." : "Please wait.";
        break;
    case UiScreen_List:
        drawList(view);
        hint = "\xee\x83\xa0 Select    \xee\x83\xa1 Back";
        break;
    case UiScreen_Offer:
        drawCard(Panel, false);
        drawCentered(center, Panel.y + 80, 38, UI_TEXT, view->title);
        drawLines(center, Panel.y + 150, Panel.width - 100, 25, UI_SOFT, view->text);
        drawButton(OfferButtons[0], view->selected == 0, 30, view->button);
        drawButton(OfferButtons[1], view->selected == 1, 30, view->other);
        hint = "\xee\x83\xa0 Select    \xee\x83\xa1 Back";
        break;
    case UiScreen_Result:
        drawCard(Panel, false);
        drawCentered(center, Panel.y + 80, 38, view->good ? UI_GREEN : UI_RED, view->title);
        drawLines(center, Panel.y + 140, Panel.width - 100, 25, UI_SOFT, view->text);
        fillRect(CloseButton, 12, UI_BLUE, 255);
        drawCentered(center, CloseButton.y + 47, 32, UI_WHITE, view->button);
        hint = "\xee\x83\xa0 Select";
        break;
    }
    drawText(UI_WIDTH - 60 - textWidth(hint, 26), 690, 26, UI_TEXT, hint);
}

static bool contains(Rect r, int x, int y) {
    return x >= r.x && y >= r.y && x < r.x + r.width && y < r.y + r.height;
}

int uiButtonAt(const UiView* view, int x, int y) {
    if (view->screen == UiScreen_Menu || view->screen == UiScreen_Offer) {
        const bool menu = view->screen == UiScreen_Menu;
        const Rect* buttons = menu ? MenuButtons : OfferButtons;
        for (int i = 0; i < (menu ? UI_MENU_BUTTONS : 2); i++)
            if (contains(buttons[i], x, y)) return i;
    }
    for (unsigned i = 0; view->screen == UiScreen_List && i < UI_LIST_ROWS &&
         view->first_row + i < view->row_count; i++)
        if (contains(rowRect(i), x, y)) return (int)(view->first_row + i);
    return view->screen == UiScreen_Result && contains(CloseButton, x, y) ? 0 : -1;
}

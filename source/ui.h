// SPDX-License-Identifier: GPL-2.0-only
// Software drawing into a 1280x720 RGBA8888 picture. It uses no services, so
// it goes on working while HEN is being replaced.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UI_WIDTH 1280
#define UI_HEIGHT 720
#define UI_MENU_BUTTONS 3
#define UI_LIST_ROWS 5
#define UI_RGB(r, g, b) (0xff000000u | (uint32_t)(b) << 16 | (uint32_t)(g) << 8 | (uint32_t)(r))

#define UI_BACKGROUND UI_RGB(245, 245, 246)
#define UI_CARD UI_RGB(255, 255, 255)
#define UI_LINE UI_RGB(214, 214, 218)
#define UI_WHITE UI_RGB(255, 255, 255)
#define UI_TEXT UI_RGB(36, 36, 40)
#define UI_SOFT UI_RGB(100, 100, 108)
#define UI_BLUE UI_RGB(30, 110, 230)
#define UI_GREEN UI_RGB(24, 130, 62)
#define UI_RED UI_RGB(200, 40, 40)

/// A line of UiScreen_List.
typedef struct {
    char title[96];
    char mark[32]; ///< Beside the title, or empty.
    char note[64]; ///< On the right.
    char text[256];
} UiRow;

/// Everything that the screen shows.
typedef struct {
    const char* installed; ///< Installed version, top right.
    enum { UiScreen_Menu, UiScreen_Busy, UiScreen_List, UiScreen_Offer, UiScreen_Result } screen;
    unsigned selected;     ///< The selected button or row.
    const UiRow* rows;     ///< UiScreen_List
    unsigned row_count;
    unsigned first_row;    ///< The topmost one on the screen.
    const char* title;     ///< The other screens' heading and text.
    const char* text;      ///< Lines end with '\n'.
    float fraction;        ///< UiScreen_Busy: 0 to 1, or negative when unknown.
    bool locked;           ///< UiScreen_Busy: the HOME Button is blocked.
    bool good;             ///< UiScreen_Result
    const char* button;    ///< UiScreen_Result, and UiScreen_Offer's first one.
    const char* other;     ///< UiScreen_Offer's second one.
    double seconds;        ///< For the animations.
} UiView;

/// The system's fonts: text, and the button symbols. They are not copied.
bool uiInitialize(const void* text_font, const void* symbol_font);
/// stride is in pixels.
void uiDraw(uint32_t* pixels, size_t stride, const UiView* view);
/// The button or row of the view at a point, or -1.
int uiButtonAt(const UiView* view, int x, int y);

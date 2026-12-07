// SPDX-License-Identifier: GPL-2.0-only
// Runs the updater against a server and a folder in place of the SD card, or
// writes the screens as PPM pictures. See test.sh.
#define OPENSSL_SUPPRESS_DEPRECATED
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../source/ui.h"
#include "../source/update.h"

static unsigned g_before;

static void progress(const char* title, const char* text, float fraction) {
    static char last[64];
    (void)text;
    (void)fraction;
    if (strcmp(last, title)) printf("  %s\n", title);
    snprintf(last, sizeof(last), "%s", title);
}

static void beforeInstall(void) {
    g_before++;
}

static void* readFont(const char* path) {
    FILE* file = fopen(path, "rb");
    if (!file) exit(2);
    void* font = malloc(1 << 25);
    if (!fread(font, 1, 1 << 25, file)) exit(2);
    fclose(file);
    return font;
}

static void writeScreen(const char* path, UiView view) {
    static uint32_t pixels[UI_WIDTH * UI_HEIGHT];
    view.installed = "20261201.1";
    view.seconds = 1.3;
    uiDraw(pixels, UI_WIDTH, &view);
    FILE* file = fopen(path, "wb");
    if (!file) exit(2);
    fprintf(file, "P6 %d %d 255\n", UI_WIDTH, UI_HEIGHT);
    for (size_t i = 0; i < UI_WIDTH * UI_HEIGHT; i++) fwrite(&pixels[i], 1, 3, file);
    fclose(file);
}

int main(int argc, char** argv) {
    if (argc == 3 && !strcmp(argv[1], "update")) {
        UpdateInfo info;
        UpdateResult result = updateCheck(argv[2], progress, &info);
        if (result == UpdateResult_Available)
            result = updateInstall(progress, beforeInstall, &info);
        printf("result %d version %s locked %u error \"%s\"\n", result, info.version,
               g_before, info.error);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "zip")) {
        UpdateInfo info;
        UpdateResult result = updateFindZip(&info);
        if (result == UpdateResult_Available)
            result = updateInstallZip(progress, beforeInstall, &info);
        printf("result %d version %s older %d locked %u error \"%s\"\n", result, info.version,
               info.older, g_before, info.error);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "screens")) {
        void* font = readFont(argv[2]);
        if (!uiInitialize(font, font)) return 1;
        writeScreen("menu.ppm", (UiView){.screen = UiScreen_Menu});
        writeScreen("busy.ppm", (UiView){.screen = UiScreen_Busy, .title = "Downloading",
            .text = "kaiHEN 20261206: 12.4 of 21.0 MB", .fraction = 0.59f});
        writeScreen("offer.ppm", (UiView){.screen = UiScreen_Offer, .title = "Update found",
            .button = "Download and reload",
            .text = "kaiHEN 20261208 is available (21.7 MB).\nDownload it and reload into it?\n"
                    "Any running plugin process will be restarted."});
        writeScreen("nozip.ppm", (UiView){.screen = UiScreen_Result, .button = "OK",
            .title = "No release zip found",
            .text = "The zip needs to be on the root of the SD card, not in a folder.\n"
                    "Its name must be like kaiHEN-20261201.zip."});
        writeScreen("done.ppm", (UiView){.screen = UiScreen_Result, .good = true,
            .title = "kaiHEN reload complete", .button = "Close",
            .text = "kaiHEN 20261206 was installed.\nPlugins: 4 started, 1 failed.\n"
                    "Mods are off until the console restarts."});
        writeScreen("failed.ppm", (UiView){.screen = UiScreen_Result, .title = "Restart needed",
            .button = "OK", .text = "kaiHEN 20261206 was installed.\nThe running kaiHEN cannot "
                                    "reload itself. Restart the console once."});
        return 0;
    }
    return 2;
}

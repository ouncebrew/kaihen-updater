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
    if (argc == 2 && !strcmp(argv[1], "list")) {
        unsigned count = 0;
        const UpdateZip* zips = updateFindZips(progress, &count);
        for (unsigned i = 0; i < count; i++)
            printf("[%s] %s%s%s%s%s\n", zips[i].name, zips[i].version,
                   zips[i].latest ? " latest" : "", zips[i].installed ? " installed" : "",
                   zips[i].older ? " older" : "", zips[i].no_reload ? " restart" : "");
        printf("count %u\n", count);
        return 0;
    }
    // zip NAME keep|delete
    if (argc == 2 && !strcmp(argv[1], "reload")) {
        puts(updateCanReload() ? "yes" : "no");
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "zip")) {
        unsigned count = 0;
        const UpdateZip* zips = updateFindZips(progress, &count);
        while (count && strcmp(zips->name, argv[2])) zips++, count--;
        if (!count) return 2;
        UpdateInfo info;
        const UpdateResult result = updateInstallZip(zips, !strcmp(argv[3], "delete"), progress,
                                                     beforeInstall, &info);
        printf("result %d version %s locked %u error \"%s\"\n", result, info.version, g_before,
               info.error);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "screens")) {
        void* font = readFont(argv[2]);
        if (!uiInitialize(font, font)) return 1;
        writeScreen("menu.ppm", (UiView){.screen = UiScreen_Menu});
        writeScreen("busy.ppm", (UiView){.screen = UiScreen_Busy, .title = "Downloading",
            .text = "kaiHEN 20261206: 12.4 of 21.0 MB", .fraction = 0.59f});
        writeScreen("offer.ppm", (UiView){.screen = UiScreen_Offer, .title = "Update found",
            .button = "Download and reload", .other = "Not now",
            .text = "kaiHEN 20261208 is available (21.7 MB).\nDownload it and reload into it?\n"
                    "Any running plugin process will be restarted."});
        writeScreen("nozip.ppm", (UiView){.screen = UiScreen_Result, .button = "OK",
            .title = "No kaiHEN zip found",
            .text = "Put a zip with kaiHEN's files on the root of the SD card, not in a folder."});
        static const UiRow rows[7] = {
            {"kaiHEN 20261215", "Latest", "21.7 MB", "kaiHEN-20261215.zip"},
            {"kaiHEN 20261214", "", "21.7 MB", "my backup.zip"},
            {"kaiHEN 20261201.1", "Installed", "Needs a restart    21.0 MB",
             "a zip with a very long name that a browser or a person gave it and that does not "
             "fit on one line of the list (1).zip"},
            {"kaiHEN 20261130", "", "Needs a restart    20.1 MB", "old.zip"},
            {"kaiHEN 20261129", "", "Needs a restart    20.1 MB", "older.zip"}};
        writeScreen("list.ppm", (UiView){.screen = UiScreen_List, .rows = rows, .row_count = 7,
            .title = "Choose a version to install", .selected = 1});
        writeScreen("keep.ppm", (UiView){.screen = UiScreen_Offer,
            .title = "Install kaiHEN 20261130", .button = "Keep zip and install",
            .other = "Delete zip and install",
            .text = "This is older than the installed version.\nIt cannot be reloaded into: the "
                    "console must be restarted.\nKeep the zip after installing, or delete it?"});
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

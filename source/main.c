// SPDX-License-Identifier: GPL-2.0-only
// KaiHEN Updater: updates kaiHEN, and replaces the running HEN without restarting
// the console. It stays open meanwhile, with the HOME Button blocked. When it
// is closed all the same, it finishes an installation, and withdraws a reload
// that has changed nothing yet.
#include <stdio.h>
#include <string.h>
#include <switch.h>
#include <kaihen.h>
#include "ui.h"
#include "update.h"

/// How long HEN may take to begin a reload.
#define BEGIN_SECONDS 15
/// After this long without an end, the user gets the HOME Button back.
#define RELOAD_SECONDS 120

/// 1 makes the exit close the whole program, not return to hbmenu.
u32 __nx_applet_exit_mode = 0;

/// What the worker thread tells the screen. Under g_lock.
typedef struct {
    char title[64];
    char text[640];
    float fraction;
    bool locked;      ///< Block the HOME Button, and stay open.
    bool lock_done;   ///< The screen has done that.
    u64 reload_start; ///< The tick when the reload began, or zero.
    bool finished;
    int offer;        ///< Finished, and the user may start this job. Or zero.
    bool good;
    bool exit_home;   ///< hbmenu's sessions are gone: close the whole program.
} WorkerState;

static Mutex g_lock;
static WorkerState g_worker;
/// The console wants to close the program. Under g_lock.
static bool g_closing;
/// The first ones are the menu's buttons.
static enum { Job_Check, Job_FindZip, Job_Reload, Job_Install, Job_InstallZip } g_job;
static UpdateInfo g_info;
/// The zips that Job_FindZip found, and what the user chose.
static const UpdateZip* g_zips;
static unsigned g_zip_count;
static unsigned g_zip;
static bool g_delete_zip;
static Service g_hen;
static Result g_hen_result;

static void showProgress(const char* title, const char* text, float fraction) {
    mutexLock(&g_lock);
    snprintf(g_worker.title, sizeof(g_worker.title), "%s", title);
    snprintf(g_worker.text, sizeof(g_worker.text), "%s", text);
    g_worker.fraction = fraction;
    mutexUnlock(&g_lock);
}

static bool closing(void) {
    mutexLock(&g_lock);
    const bool result = g_closing;
    mutexUnlock(&g_lock);
    return result;
}

/// Returns once the program stays open. It never does when the program is
/// already closing: nothing must begin then.
static void lockHome(void) {
    for (bool done = false; !done;) {
        mutexLock(&g_lock);
        if (!g_closing) g_worker.locked = true;
        done = g_worker.lock_done;
        mutexUnlock(&g_lock);
        if (!done) svcSleepThread(5000000);
    }
}

static void finish(bool good, bool exit_home, const char* title, const char* text) {
    mutexLock(&g_lock);
    // The screen has already given up on a reload that took too long.
    if (!g_worker.finished) {
        snprintf(g_worker.title, sizeof(g_worker.title), "%s", title);
        snprintf(g_worker.text, sizeof(g_worker.text), "%s", text);
        g_worker.good = good;
        g_worker.exit_home = exit_home;
        g_worker.finished = true;
    }
    mutexUnlock(&g_lock);
}

//-----------------------------------------------------------------------------
// The worker thread
//-----------------------------------------------------------------------------

static const char* stageText(u32 stage) {
    switch (stage) {
    case HenReloadStage_CheckRo:
    case HenReloadStage_StartProcess:
    case HenReloadStage_HandOver: return "Starting the new kaiHEN";
    case HenReloadStage_CheckIdle:
    case HenReloadStage_LayeredFs: return "Taking out LayeredFS";
    case HenReloadStage_Plugins: return "Closing the plugins";
    case HenReloadStage_SwitchRo:
    case HenReloadStage_Finish: return "Switching to the new kaiHEN";
    default: return "Preparing";
    }
}

/// Follows the old HEN until it has exited. False when the reload failed.
static bool followOldHen(const char* prefix) {
    char text[640];
    const u64 deadline = armGetSystemTick() + armNsToTicks(BEGIN_SECONDS * 1000000000ull);
    HenReloadStatus status = {0};
    bool withdrawn = false;
    while (R_SUCCEEDED(henGetReloadStatus(&g_hen, &status))) {
        if (status.phase == HenReloadPhase_None ||
            (status.phase == HenReloadPhase_Failed && status.result == KERNELRESULT(Cancelled))) {
            snprintf(text, sizeof(text), "%sThe old kaiHEN is still running.", prefix);
            finish(false, false, "The reload was cancelled", text);
            return false;
        }
        // When it is too late for that, kaiHEN finishes without this program.
        if (!withdrawn && closing()) {
            withdrawn = true;
            henCancelReload(&g_hen);
            continue;
        }
        const bool busy = status.phase == HenReloadPhase_Waiting &&
            armGetSystemTick() > deadline && R_SUCCEEDED(henCancelReload(&g_hen));
        if (busy || status.phase == HenReloadPhase_Failed) {
            if (busy)
                snprintf(text, sizeof(text), "%skaiHEN is busy. Nothing was reloaded. Try again.",
                         prefix);
            else
                snprintf(text, sizeof(text), "%sThe old kaiHEN is still running (step %u, 0x%x). "
                         "/kaihen/hen-reload.txt says more.", prefix, status.stage, status.result);
            finish(false, false, "The reload failed", text);
            return false;
        }
        showProgress("Reloading kaiHEN", stageText(status.stage),
                     0.05f + 0.07f * (float)status.stage);
        svcSleepThread(50000000);
    }
    return true;
}

static void reload(const char* prefix) {
    char text[640];
    if (R_FAILED(g_hen_result)) {
        snprintf(text, sizeof(text), "%sCould not connect to kaiHEN (0x%x). Restart the console.",
                 prefix, g_hen_result);
        finish(false, false, "The reload failed", text);
        return;
    }
    if (!updateCanReload()) {
        finish(false, false, "Restart needed", "The kaiHEN on the SD card has no hot reload. "
               "Restart the console to use it.");
        return;
    }
    lockHome();
    if (closing()) {
        snprintf(text, sizeof(text), "%skaiHEN was not reloaded.", prefix);
        finish(false, false, "The reload was cancelled", text);
        return;
    }
    showProgress("Reloading kaiHEN", "Preparing", 0);
    Service next = {0};
    Result rc = henReloadFromApplication(&g_hen, &next);
    if (rc == KAIHEN_RESULT_UNKNOWN_COMMAND) {
        snprintf(text, sizeof(text), "%sThe running kaiHEN cannot reload itself. "
                 "Restart the console once.", prefix);
        finish(false, false, "Restart needed", text);
        return;
    }
    if (R_FAILED(rc)) {
        snprintf(text, sizeof(text), "%skaiHEN cannot reload now (0x%x). Try again; if it stays so, "
                 "restart the console.", prefix, rc);
        finish(false, false, "The reload failed", text);
        return;
    }
    mutexLock(&g_lock);
    g_worker.reload_start = armGetSystemTick();
    mutexUnlock(&g_lock);
    if (!followOldHen(prefix)) {
        svcCloseHandle(next.session);
        return;
    }

    // Only the new HEN answers from here on. This program's session with RO
    // ends too: the new HEN replaces RO.
    HenReloadStatus status = {0};
    while (R_SUCCEEDED(rc = henGetReloadStatus(&next, &status)) &&
           status.phase != HenReloadPhase_Finished && status.phase != HenReloadPhase_Failed) {
        showProgress("Reloading kaiHEN", status.stage == HenReloadStage_ReplaceRo
                     ? "Reloading RO" : status.phase == HenReloadPhase_Plugins
                     ? "Setting up LayeredFS and starting the plugins" : "Waiting for the new kaiHEN",
                     status.phase == HenReloadPhase_Plugins ? 0.8f : 0.7f);
        svcSleepThread(50000000);
    }
    if (R_SUCCEEDED(rc) && status.phase == HenReloadPhase_Failed) {
        snprintf(text, sizeof(text), "%sThe new RO does not answer (0x%x). Restart the console.",
                 prefix, status.result);
        finish(false, true, "The reload failed", text);
        return;
    }
    HenLayeredFsStatus layeredfs = {0};
    if (R_SUCCEEDED(rc)) rc = henGetLayeredFsStatus(&next, &layeredfs);
    if (R_FAILED(rc)) {
        snprintf(text, sizeof(text), "%sThe new kaiHEN does not answer (0x%x). Restart the console.",
                 prefix, rc);
        finish(false, true, "The reload failed", text);
        return;
    }
    const bool mods_lost = layeredfs.phase != HenLayeredFsPhase_Ready &&
        !(layeredfs.phase == HenLayeredFsPhase_Disabled &&
          layeredfs.disabled_reason == HenLayeredFsDisabledReason_UserSwitch);
    char failed[48] = "";
    if (status.plugins_failed)
        snprintf(failed, sizeof(failed), ", %u failed", status.plugins_failed);
    char problem[96] = "";
    if (status.stage == HenReloadStage_ReplaceRo)
        snprintf(problem, sizeof(problem), "\nRO was not reloaded (0x%x): restart the console.",
                 status.result);
    else if (R_FAILED(status.result))
        snprintf(problem, sizeof(problem), "\nOne step failed (0x%x): see /kaihen/hen-reload.txt.",
                 status.result);
    snprintf(text, sizeof(text), "%sPlugins: %u started%s.%s%s", prefix, status.plugins_started,
             failed, mods_lost ? "\nMods are off until the console restarts." : "", problem);
    finish(!problem[0], true, "kaiHEN reload complete", text);
}

static void offer(int job, const char* title, const char* text) {
    mutexLock(&g_lock);
    g_worker.offer = job;
    mutexUnlock(&g_lock);
    finish(true, false, title, text);
}

static void reloadInstalled(void) {
    char text[256];
    snprintf(text, sizeof(text), "kaiHEN %s was installed.\n%s", g_info.version,
             g_info.zip_left ? "The zip could not be deleted.\n" : "");
    reload(text);
}

static void findZips(void) {
    g_zips = updateFindZips(showProgress, &g_zip_count);
    if (g_zip_count)
        offer(Job_InstallZip, "", "");
    else
        finish(false, false, "No kaiHEN zip found",
               "Put a zip with kaiHEN's files on the root of the SD card, not in a folder.");
}

static void installZip(void) {
    if (updateInstallZip(&g_zips[g_zip], g_delete_zip, showProgress, lockHome, &g_info) !=
        UpdateResult_Installed) {
        finish(false, false, "The installation failed", g_info.error);
    } else if (g_info.no_reload) {
        char text[256];
        snprintf(text, sizeof(text), "kaiHEN %s was installed.\n%sRestart the console to use it.",
                 g_info.version, g_info.zip_left ? "The zip could not be deleted.\n" : "");
        finish(true, false, "Restart needed", text);
    } else {
        reloadInstalled();
    }
}

static void workerMain(void* argument) {
    (void)argument;
    if (g_job == Job_Reload) {
        reload("");
        return;
    }
    if (g_job == Job_FindZip) {
        findZips();
        return;
    }
    if (g_job == Job_InstallZip) {
        installZip();
        return;
    }
    char text[640];
    const Result rc = socketInitializeDefault();
    if (R_FAILED(rc)) {
        snprintf(text, sizeof(text), "The network is not available (0x%x).", rc);
        finish(false, false, "The update failed", text);
        return;
    }
    const UpdateResult result = g_job == Job_Check
        ? updateCheck(UPDATE_SERVER, showProgress, &g_info)
        : updateInstall(showProgress, lockHome, &g_info);
    socketExit();
    switch (result) {
    case UpdateResult_Failed:
        finish(false, false, "The update failed", g_info.error);
        break;
    case UpdateResult_Current:
        snprintf(text, sizeof(text), "The latest release is %s.", g_info.version);
        finish(true, false, "kaiHEN is up to date", text);
        break;
    case UpdateResult_Available:
        snprintf(text, sizeof(text), "kaiHEN %s is available (%.1f MB).\n"
                 "Download it and reload into it?\n"
                 "Any running plugin process will be restarted.", g_info.version,
                 g_info.megabytes);
        offer(Job_Install, "Update found", text);
        break;
    case UpdateResult_Installed:
        reloadInstalled();
        break;
    }
}

//-----------------------------------------------------------------------------
// The screen
//-----------------------------------------------------------------------------

static bool startWorker(Thread* thread, int job) {
    memset(&g_worker, 0, sizeof(g_worker));
    g_worker.fraction = -1;
    g_job = job;
    if (R_FAILED(threadCreate(thread, workerMain, NULL, NULL, 0x20000, 0x2c, -2))) return false;
    if (R_SUCCEEDED(threadStart(thread))) return true;
    threadClose(thread);
    return false;
}

/// Blocks the HOME Button, and makes the console wait when it closes the
/// program in another way.
static void blockHome(bool block) {
    static bool blocked;
    if (block == blocked) return;
    blocked = block;
    if (block) {
        appletLockExit();
        appletBeginBlockingHomeButtonShortAndLongPressed(0);
    } else {
        appletEndBlockingHomeButtonShortAndLongPressed();
        appletUnlockExit();
    }
}

/// The console wants to close the program. True while the worker thread does
/// something that must end first.
static bool mustStayOpen(bool busy) {
    mutexLock(&g_lock);
    g_closing = true;
    const bool stay = busy && g_worker.locked;
    mutexUnlock(&g_lock);
    return stay;
}

/// Shows the zips, with the one at index selected.
static void showZips(UiView* view, unsigned index) {
    static UiRow rows[64];
    const unsigned limit = sizeof(rows) / sizeof(rows[0]);
    view->row_count = g_zip_count < limit ? g_zip_count : limit;
    for (unsigned i = 0; i < view->row_count; i++) {
        const UpdateZip* zip = &g_zips[i];
        snprintf(rows[i].title, sizeof(rows[i].title), "kaiHEN %s", zip->version);
        snprintf(rows[i].mark, sizeof(rows[i].mark), "%s%s%s", zip->latest ? "Latest" : "",
                 zip->latest && zip->installed ? ", " : "", zip->installed ? "Installed" : "");
        snprintf(rows[i].note, sizeof(rows[i].note), "%s%.1f MB",
                 zip->no_reload ? "Needs a restart    " : "", zip->megabytes);
        snprintf(rows[i].text, sizeof(rows[i].text), "%s", zip->name);
    }
    view->rows = rows;
    view->title = "Choose a version to install";
    view->selected = index;
    view->screen = UiScreen_List;
}

/// Asks what to do with the zip. Nothing is installed before the answer.
static void askAboutZip(UiView* view) {
    static char title[96], text[512];
    g_zip = view->selected;
    const UpdateZip* zip = &g_zips[g_zip];
    snprintf(title, sizeof(title), "Install kaiHEN %s", zip->version);
    snprintf(text, sizeof(text), "%s%s\nKeep the zip after installing, or delete it?",
             zip->older ? "This is older than the installed version.\n" : "",
             zip->no_reload ? "It cannot be reloaded into: the console must be restarted."
                            : "Any running plugin process will be restarted.");
    view->title = title;
    view->text = text;
    view->button = "Keep zip and install";
    view->other = "Delete zip and install";
    view->selected = 0;
    view->screen = UiScreen_Offer;
}

static void runScreen(Framebuffer* framebuffer) {
    static char installed[64];
    static WorkerState worker;
    updateInstalledVersion(installed, sizeof(installed));
    UiView view = {.installed = installed, .screen = UiScreen_Menu};
    PadState pad;
    padConfigureInput(8, HidNpadStyleSet_NpadStandard);
    padInitializeAny(&pad);
    hidInitializeTouchScreen();
    Thread thread = {0};
    bool touched = false;
    bool close = false;

    for (;;) {
        if (!appletMainLoop()) close = true;
        if (close && !mustStayOpen(view.screen == UiScreen_Busy)) {
            // Not to hbmenu, and a worker thread that still runs ends with
            // the process.
            __nx_applet_exit_mode = 1;
            break;
        }
        padUpdate(&pad);
        const u64 down = padGetButtonsDown(&pad);
        HidTouchScreenState touch = {0};
        hidGetTouchScreenStates(&touch, 1);
        const int tapped = touch.count && !touched
            ? uiButtonAt(&view, (int)touch.touches[0].x, (int)touch.touches[0].y) : -1;
        touched = touch.count != 0;
        const bool pressed = (down & HidNpadButton_A) || tapped >= 0;

        if (view.screen == UiScreen_Menu) {
            if (down & HidNpadButton_Plus) break;
            if ((down & HidNpadButton_AnyUp) && view.selected) view.selected--;
            if ((down & HidNpadButton_AnyDown) && view.selected + 1 < UI_MENU_BUTTONS)
                view.selected++;
            if (tapped >= 0) view.selected = (unsigned)tapped;
            if (pressed && startWorker(&thread, (int)view.selected)) {
                appletSetAutoSleepDisabled(true);
                view.screen = UiScreen_Busy;
            }
        } else if (view.screen == UiScreen_List) {
            if ((down & HidNpadButton_AnyUp) && view.selected) view.selected--;
            if ((down & HidNpadButton_AnyDown) && view.selected + 1 < view.row_count)
                view.selected++;
            if (tapped >= 0) view.selected = (unsigned)tapped;
            if (view.selected < view.first_row) view.first_row = view.selected;
            if (view.selected >= view.first_row + UI_LIST_ROWS)
                view.first_row = view.selected - UI_LIST_ROWS + 1;
            if (down & HidNpadButton_B) {
                view.selected = Job_FindZip;
                view.screen = UiScreen_Menu;
            } else if (pressed) {
                askAboutZip(&view);
            }
        } else if (view.screen == UiScreen_Offer) {
            const bool zip = worker.offer == Job_InstallZip;
            if (down & HidNpadButton_AnyLeft) view.selected = 0;
            if (down & HidNpadButton_AnyRight) view.selected = 1;
            if (tapped >= 0) view.selected = (unsigned)tapped;
            g_delete_zip = view.selected == 1;
            if (zip && (down & HidNpadButton_B)) {
                showZips(&view, g_zip);
            } else if ((down & HidNpadButton_B) || (pressed && !zip && view.selected)) {
                view.selected = 0;
                view.screen = UiScreen_Menu;
            } else if (pressed && startWorker(&thread, worker.offer)) {
                appletSetAutoSleepDisabled(true);
                view.screen = UiScreen_Busy;
            }
        } else if (view.screen == UiScreen_Result && pressed) {
            if (worker.exit_home) {
                // hbmenu could not go on: what it had from the old HEN is gone.
                __nx_applet_exit_mode = 1;
                break;
            }
            updateInstalledVersion(installed, sizeof(installed));
            view.screen = UiScreen_Menu;
        }

        if (view.screen == UiScreen_Busy) {
            mutexLock(&g_lock);
            const u64 start = g_worker.reload_start;
            if (!g_worker.finished && start &&
                armGetSystemTick() - start > armNsToTicks(RELOAD_SECONDS * 1000000000ull)) {
                strcpy(g_worker.title, "The reload is stuck");
                strcpy(g_worker.text, "kaiHEN did not finish. Restart the console.");
                g_worker.exit_home = g_worker.finished = true;
                g_worker.good = false;
                worker = g_worker;
                // The thread still waits for HEN: leave it.
            } else {
                worker = g_worker;
                if (worker.finished) {
                    mutexUnlock(&g_lock);
                    threadWaitForExit(&thread);
                    threadClose(&thread);
                    mutexLock(&g_lock);
                }
            }
            mutexUnlock(&g_lock);
            view.title = worker.title;
            view.text = worker.text;
            view.fraction = worker.fraction;
            view.locked = worker.locked;
            view.good = worker.good;
            // The lock that ends with the program's exit goes last.
            if (!close || !worker.finished) blockHome(worker.locked && !worker.finished);
            if (worker.locked && !worker.lock_done) {
                mutexLock(&g_lock);
                g_worker.lock_done = true;
                mutexUnlock(&g_lock);
            }
            if (worker.finished) {
                appletSetAutoSleepDisabled(false);
                view.button = worker.offer ? "Download and reload" :
                    worker.exit_home ? "Close" : "OK";
                view.other = "Not now";
                view.selected = 0;
                view.screen = worker.offer ? UiScreen_Offer : UiScreen_Result;
                if (worker.offer == Job_InstallZip) {
                    view.first_row = 0;
                    showZips(&view, 0);
                }
            }
        }

        view.seconds = (double)armTicksToNs(armGetSystemTick()) / 1e9;
        u32 stride = 0;
        u32* pixels = framebufferBegin(framebuffer, &stride);
        uiDraw(pixels, stride / sizeof(u32), &view);
        framebufferEnd(framebuffer);
    }
    blockHome(false);
}

int main(void) {
    // Everything that needs the service manager is opened now: the one that
    // hbmenu got from the old HEN ends with it.
    Service ro = {0};
    g_hen_result = kaihenGetRoSession(&ro);
    if (R_SUCCEEDED(g_hen_result)) g_hen_result = kaihenOpenHomebrewSession(&ro, &g_hen);

    PlFontData text_font = {0}, symbol_font = {0};
    Framebuffer framebuffer = {0};
    if (R_SUCCEEDED(plInitialize(PlServiceType_User))) {
        if (R_SUCCEEDED(plGetSharedFontByType(&text_font, PlSharedFontType_Standard)) &&
            R_SUCCEEDED(plGetSharedFontByType(&symbol_font, PlSharedFontType_NintendoExt)) &&
            uiInitialize(text_font.address, symbol_font.address) &&
            R_SUCCEEDED(framebufferCreate(&framebuffer, nwindowGetDefault(), UI_WIDTH, UI_HEIGHT,
                                          PIXEL_FORMAT_RGBA_8888, 2))) {
            framebufferMakeLinear(&framebuffer);
            runScreen(&framebuffer);
            framebufferClose(&framebuffer);
        }
        plExit();
    }
    if (g_hen.session) svcCloseHandle(g_hen.session);
    return 0;
}

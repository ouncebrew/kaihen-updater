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
/// Longest wait for one plugin to stop or start.
#define PLUGIN_SECONDS 30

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
    /// Finished, and the user may start this job. Or zero. With Job_Apps, the
    /// user may start Job_Install instead.
    int offer;
    bool good;
    bool exit_home;   ///< hbmenu's sessions are gone: close the whole program.
} WorkerState;

static Mutex g_lock;
static WorkerState g_worker;
/// The console wants to close the program. Under g_lock.
static bool g_closing;
/// The first ones are the menu's buttons.
static enum { Job_Check, Job_FindZip, Job_Reload, Job_Install, Job_InstallZip, Job_Apps } g_job;
static UpdateInfo g_info;
/// The zips that Job_FindZip found, and what the user chose.
static const UpdateZip* g_zips;
static unsigned g_zip_count;
static unsigned g_zip;
static bool g_delete_zip;
/// The user also wants the apps of the release.
static bool g_apps;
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

/// HEN takes some steps again, or in another order than their numbers have:
/// the bar only goes forward.
static float g_reload_fraction;

static float stageFraction(u32 stage) {
    const float fraction = 0.05f + 0.07f * (float)stage;
    if (fraction > g_reload_fraction) g_reload_fraction = fraction;
    return g_reload_fraction;
}

/// The screen gives up on a reload that takes too long after this.
static void watchReload(bool watch) {
    mutexLock(&g_lock);
    g_worker.reload_start = watch ? armGetSystemTick() : 0;
    mutexUnlock(&g_lock);
}

/// The plugins that this program stopped for a reload.
static HenPluginName g_stopped[HEN_MAX_PLUGINS];
static unsigned g_stopped_count;

/// Runs a plugin action and waits for its end.
static Result runPluginAction(const HenPluginName* name, HenPluginAction action) {
    const u64 deadline = armGetSystemTick() + armNsToTicks(PLUGIN_SECONDS * 1000000000ull);
    Result rc;
    while ((rc = henRunPluginAction(&g_hen, name, action)) == KAIHEN_RESULT_PLUGIN_BUSY &&
           armGetSystemTick() < deadline)
        svcSleepThread(50000000);
    HenPluginActionStatus status = {0};
    while (R_SUCCEEDED(rc) && R_SUCCEEDED(rc = henGetPluginActionStatus(&g_hen, &status))) {
        if (status.phase == HenPluginActionPhase_Finished) return status.result;
        if (armGetSystemTick() > deadline) return KAIHEN_RESULT_PLUGIN_BUSY;
        svcSleepThread(50000000);
    }
    return rc;
}

/// Stops every running plugin, and remembers it. False when none was stopped.
static bool stopPlugins(void) {
    // The list changes while they stop.
    HenPluginName names[HEN_MAX_PLUGINS];
    unsigned count = 0;
    while (count < HEN_MAX_PLUGINS &&
           R_SUCCEEDED(henGetRunningPluginName(&g_hen, count, &names[count])))
        count++;
    for (unsigned i = 0; i < count && !closing(); i++) {
        showProgress("Reloading kaiHEN", "Closing the plugins to free memory", g_reload_fraction);
        const Result rc = runPluginAction(&names[i], HenPluginAction_Stop);
        // One that is slow to close may still end later.
        if (R_SUCCEEDED(rc) || rc == KAIHEN_RESULT_PLUGIN_STILL_RUNNING)
            g_stopped[g_stopped_count++] = names[i];
    }
    return g_stopped_count != 0;
}

/// Ends a reload that left the old HEN running, which does not start the
/// plugins again that this program stopped.
static void giveUp(bool good, const char* title, const char* text) {
    char message[768];
    unsigned failed = 0;
    watchReload(false);
    for (unsigned i = 0; i < g_stopped_count; i++) {
        showProgress("Reloading kaiHEN", "Starting the plugins again", g_reload_fraction);
        // Unlike Start, this also works for one that was still closing.
        if (R_FAILED(runPluginAction(&g_stopped[i], HenPluginAction_Restart))) failed++;
    }
    g_stopped_count = 0;
    snprintf(message, sizeof(message), "%s", text);
    if (failed)
        snprintf(message, sizeof(message), "%s\nPlugins that did not start again: %u.", text,
                 failed);
    finish(good, false, title, message);
}

/// The new HEN starts while the old one and all plugins still run: they may
/// leave it too little memory.
static bool lacksMemory(const HenReloadStatus* status) {
    return status->stage == HenReloadStage_StartProcess &&
        (status->result == KAIHEN_RESULT_PLUGIN_EXITED ||
         status->result == KERNELRESULT(OutOfMemory) ||
         status->result == KERNELRESULT(OutOfResource));
}

typedef enum {
    OldHen_Exited,
    OldHen_Failed, ///< The screen shows why.
    OldHen_Retry,  ///< The reload failed, and may work without the plugins.
} OldHenResult;

/// Follows the old HEN until it has exited or the reload failed.
static OldHenResult followOldHen(const char* prefix) {
    char text[640];
    const u64 deadline = armGetSystemTick() + armNsToTicks(BEGIN_SECONDS * 1000000000ull);
    HenReloadStatus status = {0};
    bool withdrawn = false;
    while (R_SUCCEEDED(henGetReloadStatus(&g_hen, &status))) {
        if (status.phase == HenReloadPhase_None ||
            (status.phase == HenReloadPhase_Failed && status.result == KERNELRESULT(Cancelled))) {
            snprintf(text, sizeof(text), "%sThe old kaiHEN is still running.", prefix);
            giveUp(false, "The reload was cancelled", text);
            return OldHen_Failed;
        }
        // When it is too late for that, kaiHEN finishes without this program.
        if (!withdrawn && closing()) {
            withdrawn = true;
            henCancelReload(&g_hen);
            continue;
        }
        // The new HEN, or the running RO, does not have the command.
        if (status.phase == HenReloadPhase_Failed &&
            status.result == KAIHEN_RESULT_UNKNOWN_COMMAND) {
            snprintf(text, sizeof(text), "%skaiHEN cannot be reloaded into this version. "
                     "Restart the console to use it.", prefix);
            giveUp(prefix[0] != '\0', "Restart needed", text);
            return OldHen_Failed;
        }
        // Only once: with plugins stopped, that was the second try.
        if (status.phase == HenReloadPhase_Failed && lacksMemory(&status) && !g_stopped_count &&
            !closing()) {
            watchReload(false);
            if (stopPlugins()) return OldHen_Retry;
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
            giveUp(false, "The reload failed", text);
            return OldHen_Failed;
        }
        showProgress("Reloading kaiHEN", stageText(status.stage), stageFraction(status.stage));
        svcSleepThread(50000000);
    }
    return OldHen_Exited;
}

/// Asks the old HEN for a reload. False when that failed.
static bool requestReload(const char* prefix, Service* next) {
    char text[640];
    if (closing()) {
        snprintf(text, sizeof(text), "%skaiHEN was not reloaded.", prefix);
        giveUp(false, "The reload was cancelled", text);
        return false;
    }
    const Result rc = henReloadFromApplication(&g_hen, next);
    if (rc == KAIHEN_RESULT_UNKNOWN_COMMAND) {
        snprintf(text, sizeof(text), "%sThe running kaiHEN cannot reload itself. "
                 "Restart the console once.", prefix);
        giveUp(false, "Restart needed", text);
        return false;
    }
    if (R_FAILED(rc)) {
        snprintf(text, sizeof(text), "%skaiHEN cannot reload now (0x%x). Try again; if it stays so, "
                 "restart the console.", prefix, rc);
        giveUp(false, "The reload failed", text);
        return false;
    }
    watchReload(true);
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
    lockHome();
    g_reload_fraction = 0;
    g_stopped_count = 0;
    showProgress("Reloading kaiHEN", "Preparing", 0);
    Service next = {0};
    for (OldHenResult result = OldHen_Retry; result != OldHen_Exited;) {
        if (!requestReload(prefix, &next)) return;
        result = followOldHen(prefix);
        if (result != OldHen_Exited) svcCloseHandle(next.session);
        if (result == OldHen_Failed) return;
    }

    // Only the new HEN answers from here on. This program's session with RO
    // ends too: the new HEN replaces RO.
    Result rc;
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

/// Writes what was installed, in lines.
static void describeInstalled(char* text, size_t size) {
    snprintf(text, size, "kaiHEN %s was installed.\n%s%s%s%s", g_info.version,
             g_info.apps[0] ? "Apps: " : "", g_info.apps, g_info.apps[0] ? "\n" : "",
             g_info.zip_left ? "The zip could not be deleted.\n" : "");
}

static void reloadInstalled(void) {
    char text[384];
    describeInstalled(text, sizeof(text));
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
    if (updateInstallZip(&g_zips[g_zip], g_apps, g_delete_zip, showProgress, lockHome, &g_info) !=
        UpdateResult_Installed) {
        finish(false, false, "The installation failed", g_info.error);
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
        ? updateCheck(UPDATE_SERVER, showProgress, &g_info) : g_job == Job_Apps
        ? updateInstallApps(showProgress, lockHome, &g_info)
        : updateInstall(g_apps, showProgress, lockHome, &g_info);
    socketExit();
    switch (result) {
    case UpdateResult_Failed:
        finish(false, false, g_job == Job_Apps ? "The installation failed" : "The update failed",
               g_info.error);
        break;
    case UpdateResult_Current:
        snprintf(text, sizeof(text), "The latest release is %s.\n"
                 "Download it again (%.1f MB) and reload into it?\n"
                 "Any running plugin process will be restarted.", g_info.version,
                 g_info.megabytes);
        offer(Job_Apps, "kaiHEN is up to date", text);
        break;
    case UpdateResult_Available:
        snprintf(text, sizeof(text), "kaiHEN %s is available (%.1f MB).\n"
                 "Download it and reload into it?\n"
                 "Any running plugin process will be restarted.", g_info.version,
                 g_info.megabytes);
        offer(Job_Install, "Update found", text);
        break;
    case UpdateResult_Installed:
        if (g_job == Job_Apps) finish(true, false, "The apps were installed", g_info.apps);
        else reloadInstalled();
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
        snprintf(rows[i].note, sizeof(rows[i].note), "%.1f MB", zip->megabytes);
        snprintf(rows[i].text, sizeof(rows[i].text), "%s", zip->name);
    }
    view->rows = rows;
    view->title = "Choose a version to install";
    view->selected = index;
    view->screen = UiScreen_List;
}

static const char CheckText[] = "Also install hbmenu and the apps in its switch folder";

/// Asks what to do with the zip. Nothing is installed before the answer.
static void askAboutZip(UiView* view) {
    static char title[96], text[512];
    g_zip = view->selected;
    g_apps = false;
    const UpdateZip* zip = &g_zips[g_zip];
    snprintf(title, sizeof(title), "Install kaiHEN %s", zip->version);
    snprintf(text, sizeof(text), "%sAny running plugin process will be restarted.\n"
             "Keep the zip after installing, or delete it?",
             zip->older ? "This is older than the installed version.\n" : "");
    view->title = title;
    view->text = text;
    view->button = "Keep zip and install";
    view->other = "Delete zip and install";
    view->check = zip->apps ? CheckText : NULL;
    view->checked = false;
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
            if ((down & HidNpadButton_AnyUp) && view.check) view.selected = UI_OFFER_CHECK;
            if ((down & HidNpadButton_AnyDown) && view.selected == UI_OFFER_CHECK)
                view.selected = 0;
            if (tapped >= 0) view.selected = (unsigned)tapped;
            const bool declined = worker.offer == Job_Install && view.selected == 1;
            if (zip && (down & HidNpadButton_B)) {
                showZips(&view, g_zip);
            } else if (pressed && view.selected == UI_OFFER_CHECK) {
                g_apps = !g_apps;
            } else if ((down & HidNpadButton_B) || (pressed && declined)) {
                view.selected = 0;
                view.screen = UiScreen_Menu;
            } else if (pressed) {
                g_delete_zip = view.selected == 1;
                const bool again = worker.offer == Job_Apps && view.selected == 0;
                if (startWorker(&thread, again ? Job_Install : worker.offer)) {
                    appletSetAutoSleepDisabled(true);
                    view.screen = UiScreen_Busy;
                }
            }
            view.checked = g_apps;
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
                view.button = worker.offer == Job_Install ? "Download and reload" :
                    worker.offer == Job_Apps ? "Reinstall and reload" :
                    worker.exit_home ? "Close" : "OK";
                view.other = worker.offer == Job_Apps ? "Only hbmenu and apps" : "Not now";
                view.check = worker.offer ? CheckText : NULL;
                view.checked = g_apps = false;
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

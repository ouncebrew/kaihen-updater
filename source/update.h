// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <stdbool.h>
#include <stddef.h>

/// Shows what is being done. fraction is negative when it is not known.
typedef void (*UpdateProgress)(const char* title, const char* text, float fraction);

typedef enum {
    UpdateResult_Failed,    ///< Nothing on the SD card has changed. error says why.
    UpdateResult_Current,   ///< No newer release.
    UpdateResult_Available, ///< updateInstall would install the release.
    UpdateResult_Installed,
} UpdateResult;

typedef struct {
    char version[64]; ///< The release that was found.
    double megabytes; ///< The size of its download.
    bool no_reload;   ///< updateInstallZip: the release needs a restart.
    bool zip_left;    ///< updateInstallZip could not delete the zip.
    char error[512];
} UpdateInfo;

/// A zip with kaiHEN's files on the SD card's root.
typedef struct {
    char name[256];
    char folder[256]; ///< What the zip has before "kaihen/": "sdcard/" in a release.
    char version[64]; ///< From its system.json. The zip's name does not matter.
    double megabytes;
    bool latest;      ///< No other zip has a newer version.
    bool installed;   ///< The installed version.
    bool older;       ///< Older than the installed version.
    bool no_reload;   ///< kaiHEN cannot reload into it: the console must restart.
} UpdateZip;

/// The version in /kaihen/system.json, or "unknown".
void updateInstalledVersion(char* version, size_t size);

/// Whether kaiHEN can reload into the files on the SD card. False after a
/// release without hot reload was installed.
bool updateCanReload(void);

#define UPDATE_SERVER "https://api.github.com"

/// Asks the server, which is UPDATE_SERVER except in the host test, for the
/// latest release. It changes nothing.
UpdateResult updateCheck(const char* server, UpdateProgress progress, UpdateInfo* info);

/// Installs the release that updateCheck found, with the same info: downloads
/// its zip, checks it, puts the files of its sdcard/kaihen/ folder in place,
/// and its bootstrap.bin in /kaihen/bin, where some acquisition tools read it,
/// and deletes what is left. No other file on the SD card changes.
/// before_install is called before the first file is replaced.
UpdateResult updateInstall(UpdateProgress progress, void (*before_install)(void),
                           UpdateInfo* info);

/// Looks into every zip on the SD card's root for kaiHEN's files. Returns
/// those that have them, the newest version first, until the next call. It
/// changes nothing.
const UpdateZip* updateFindZips(UpdateProgress progress, unsigned* count);

/// As updateInstall, with a zip that updateFindZips found. It also installs a
/// release that kaiHEN cannot reload into. A failure never deletes the zip.
UpdateResult updateInstallZip(const UpdateZip* zip, bool delete_zip, UpdateProgress progress,
                              void (*before_install)(void), UpdateInfo* info);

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
    UpdateResult_NoZip,     ///< No release zip on the SD card's root.
} UpdateResult;

typedef struct {
    char version[64]; ///< The release that was found.
    double megabytes; ///< The size of its download.
    bool older;       ///< updateFindZip: older than the installed version.
    bool zip_kept;    ///< updateInstallZip could not delete the zip.
    char error[512];
} UpdateInfo;

/// The version in /kaihen/system.json, or "unknown".
void updateInstalledVersion(char* version, size_t size);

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

/// Looks for the newest kaiHEN-VERSION.zip on the SD card's root: Available or
/// NoZip. It changes nothing.
UpdateResult updateFindZip(UpdateInfo* info);

/// As updateInstall, with the zip that updateFindZip found. It deletes the zip
/// once it is installed.
UpdateResult updateInstallZip(UpdateProgress progress, void (*before_install)(void),
                              UpdateInfo* info);

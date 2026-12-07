// SPDX-License-Identifier: GPL-2.0-only
#include "update.h"

#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <json-c/json.h>
#include <minizip/unzip.h>
#ifdef __SWITCH__
#include <switch.h>
#else
#include "host.h"
#endif
#include "http.h"

#ifndef SD_ROOT
#define SD_ROOT "sdmc:"
#endif
/// The GitHub repository whose releases are installed.
#ifndef REPOSITORY
#define REPOSITORY "ouncebrew/kaihen"
#endif
#define WORK_FOLDER SD_ROOT "/kaihen/kaihen-updater"
#define ZIP_FILE WORK_FOLDER "/update.zip"
#define NEW_FOLDER WORK_FOLDER "/new"
#define OLD_FOLDER WORK_FOLDER "/old"
#define SYSTEM_FILE "kaihen/system.json"
#define HEN_FILE "kaihen/bin/hen/main"
#define BOOTSTRAP_FILE "kaihen/bin/bootstrap.bin"
/// The version of the handover between two HENs (common/hen_reload.h).
#define HEN_RELOAD_VERSION 1

#define MAX_FILES 512
#define MAX_NAME 256
#define MAX_PATH_LENGTH 600
#define MAX_JSON (4u << 20)
#define MAX_ZIP (512ull << 20)
#define COPY_SIZE 0x40000

typedef struct {
    char tag[64];
    char url[2048];
    char sha256[65];
    uint64_t size;
} Release;

typedef struct {
    char names[MAX_FILES][MAX_NAME]; ///< Below the SD card's root.
    unsigned count;
} FileList;

//-----------------------------------------------------------------------------
// Files
//-----------------------------------------------------------------------------

static bool fileExists(const char* path) {
    struct stat info;
    return !stat(path, &info);
}

/// Makes the folders that a file needs.
static bool makeParents(const char* path) {
    char folder[MAX_PATH_LENGTH];
    if (strlen(path) >= sizeof(folder)) return false;
    strcpy(folder, path);
    for (char* at = strchr(folder + strlen(SD_ROOT) + 1, '/'); at; at = strchr(at + 1, '/')) {
        *at = '\0';
        if (mkdir(folder, 0777) && errno != EEXIST && !fileExists(folder)) return false;
        *at = '/';
    }
    return true;
}

/// Only ever called with folders below WORK_FOLDER.
static void removeTree(const char* path) {
    for (;;) {
        // Deleting while reading a folder can skip entries: start again.
        char child[MAX_PATH_LENGTH] = "";
        DIR* folder = opendir(path);
        if (!folder) break;
        struct dirent* entry;
        while ((entry = readdir(folder))) {
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
            snprintf(child, sizeof(child), "%s/%s", path, entry->d_name);
            break;
        }
        closedir(folder);
        if (!child[0]) break;
        struct stat info;
        if (stat(child, &info)) return;
        if (S_ISDIR(info.st_mode)) removeTree(child);
        else unlink(child);
        if (fileExists(child)) return;
    }
    rmdir(path);
}

static char* readText(const char* path) {
    FILE* file = fopen(path, "rb");
    if (!file) return NULL;
    char* text = calloc(1, 0x10000);
    if (text) text[fread(text, 1, 0xffff, file)] = '\0';
    fclose(file);
    return text;
}

static bool readSystemFile(const char* path, char* version, size_t size, int* hen_reload) {
    char* text = readText(path);
    json_object* root = text ? json_tokener_parse(text) : NULL;
    free(text);
    json_object* value = NULL;
    const bool found = json_object_object_get_ex(root, "version", &value);
    if (found) snprintf(version, size, "%s", json_object_get_string(value));
    *hen_reload = json_object_object_get_ex(root, "hen_reload", &value)
        ? json_object_get_int(value) : 0;
    json_object_put(root);
    return found;
}

void updateInstalledVersion(char* version, size_t size) {
    int hen_reload = 0;
    if (!readSystemFile(SD_ROOT "/" SYSTEM_FILE, version, size, &hen_reload))
        snprintf(version, size, "unknown");
}

//-----------------------------------------------------------------------------
// The latest release
//-----------------------------------------------------------------------------

/// Reads a version such as 20261201 or 20261201.1.
static bool parseVersion(const char* text, unsigned long* date, unsigned long* number) {
    char* end = NULL;
    *number = 0;
    *date = strtoul(text, &end, 10);
    if (end - text != 8) return false;
    if (*end == '.') *number = strtoul(end + 1, &end, 10);
    return !*end;
}

static bool isNewer(const char* latest, const char* installed) {
    unsigned long new_date, new_number, old_date, old_number;
    if (!parseVersion(latest, &new_date, &new_number)) return false;
    // A build without a release's version.
    if (!parseVersion(installed, &old_date, &old_number)) return true;
    return new_date != old_date ? new_date > old_date : new_number > old_number;
}

typedef struct {
    char* text;
    size_t size;
} TextBuffer;

static bool appendText(void* context, const void* bytes, size_t size) {
    TextBuffer* buffer = context;
    if (size > MAX_JSON - buffer->size) return false;
    char* text = realloc(buffer->text, buffer->size + size + 1);
    if (!text) return false;
    memcpy(text + buffer->size, bytes, size);
    buffer->text = text;
    buffer->size += size;
    text[buffer->size] = '\0';
    return true;
}

static const char* getString(json_object* object, const char* key) {
    json_object* value = NULL;
    const char* text = json_object_object_get_ex(object, key, &value)
        ? json_object_get_string(value) : NULL;
    return text ? text : "";
}

/// Reads GitHub's answer about a release: its tag and its kaiHEN-TAG.zip.
static bool parseRelease(const char* text, Release* release) {
    json_object* root = json_tokener_parse(text);
    json_object* assets = NULL;
    unsigned long date, number;
    snprintf(release->tag, sizeof(release->tag), "%s", getString(root, "tag_name"));
    bool found = false;
    if (parseVersion(release->tag, &date, &number) &&
        json_object_object_get_ex(root, "assets", &assets) &&
        json_object_is_type(assets, json_type_array)) {
        char zip[96];
        snprintf(zip, sizeof(zip), "kaiHEN-%s.zip", release->tag);
        for (size_t i = 0; i < json_object_array_length(assets) && !found; i++) {
            json_object* asset = json_object_array_get_idx(assets, i);
            const char* digest = getString(asset, "digest");
            const char* url = getString(asset, "browser_download_url");
            json_object* size = NULL;
            if (strcmp(getString(asset, "name"), zip) || strncmp(digest, "sha256:", 7) ||
                strlen(digest) != 7 + 64 || strlen(url) >= sizeof(release->url) ||
                !json_object_object_get_ex(asset, "size", &size)) continue;
            strcpy(release->sha256, digest + 7);
            strcpy(release->url, url);
            release->size = (uint64_t)json_object_get_int64(size);
            found = release->size > 0 && release->size <= MAX_ZIP;
        }
    }
    json_object_put(root);
    return found;
}

//-----------------------------------------------------------------------------
// Download
//-----------------------------------------------------------------------------

typedef struct {
    FILE* file;
    const Release* release;
    uint64_t size;
    Sha256Context hash;
    UpdateProgress progress;
    bool write_failed;
} Download;

static bool writeDownload(void* context, const void* bytes, size_t size) {
    Download* download = context;
    if (size > download->release->size - download->size) return false;
    if (fwrite(bytes, 1, size, download->file) != size) {
        download->write_failed = true;
        return false;
    }
    sha256ContextUpdate(&download->hash, bytes, size);
    download->size += size;
    char text[96];
    snprintf(text, sizeof(text), "kaiHEN %s: %.1f of %.1f MB", download->release->tag,
             (double)download->size / 1e6, (double)download->release->size / 1e6);
    download->progress("Downloading", text,
                       (float)download->size / (float)download->release->size);
    return true;
}

static bool downloadZip(const Release* release, UpdateProgress progress, char* error,
                        size_t error_size) {
    static Download download;
    memset(&download, 0, sizeof(download));
    download.release = release;
    download.progress = progress;
    download.file = makeParents(ZIP_FILE) ? fopen(ZIP_FILE, "wb") : NULL;
    if (!download.file) {
        snprintf(error, error_size, "Could not write to the SD card.");
        return false;
    }
    setvbuf(download.file, NULL, _IOFBF, COPY_SIZE);
    sha256ContextCreate(&download.hash);
    bool ok = httpGet(release->url, writeDownload, &download, error, error_size);
    if (fclose(download.file) && ok) {
        download.write_failed = true;
        ok = false;
    }
    if (download.write_failed) snprintf(error, error_size, "The SD card is full or write-protected.");
    if (!ok) return false;

    unsigned char hash[32];
    char hex[65];
    sha256ContextGetHash(&download.hash, hash);
    for (int i = 0; i < 32; i++) sprintf(hex + 2 * i, "%02x", hash[i]);
    if (download.size != release->size || strcmp(hex, release->sha256)) {
        snprintf(error, error_size, "The downloaded file is damaged. Try again.");
        return false;
    }
    return true;
}

//-----------------------------------------------------------------------------
// Unpacking and installing
//-----------------------------------------------------------------------------

/// A relative path that stays below the folder it is put in.
static bool safeName(const char* name) {
    if (!*name || *name == '/' || strpbrk(name, "\\:*?\"<>|")) return false;
    for (const char* part = name; part; part = strchr(part, '/')) {
        if (*part == '/') part++;
        const size_t length = strcspn(part, "/");
        if (!length || !strncmp(part, "..", length < 2 ? 2 : length) ||
            (length == 1 && *part == '.')) return false;
    }
    return true;
}

static bool unpackFile(unzFile zip, const char* path, char* buffer) {
    if (!makeParents(path) || unzOpenCurrentFile(zip) != UNZ_OK) return false;
    FILE* file = fopen(path, "wb");
    int size = file ? 1 : -1;
    while (size > 0) {
        size = unzReadCurrentFile(zip, buffer, COPY_SIZE);
        if (size > 0 && fwrite(buffer, 1, (size_t)size, file) != (size_t)size) size = -1;
    }
    if (file && fclose(file)) size = -1;
    // Also checks the file's CRC.
    return unzCloseCurrentFile(zip) == UNZ_OK && !size;
}

/// Unpacks kaiHEN itself into NEW_FOLDER: the zip's sdcard/kaihen/ folder and
/// bootstrap.bin. hbmenu and OunceShell, which a release also has, stay as the
/// user has them.
static bool unpackZip(const char* zip_path, FileList* files, UpdateProgress progress) {
    static const char Prefix[] = "sdcard/";
    static const char Folder[] = "sdcard/kaihen/";
    unzFile zip = unzOpen64(zip_path);
    char* buffer = malloc(COPY_SIZE);
    unz_global_info64 global;
    bool ok = zip && buffer && unzGetGlobalInfo64(zip, &global) == UNZ_OK;
    for (uint64_t i = 0; ok && i < global.number_entry; i++) {
        char name[sizeof(Prefix) + MAX_NAME] = "";
        unz_file_info64 info;
        ok = (i ? unzGoToNextFile(zip) : unzGoToFirstFile(zip)) == UNZ_OK &&
            unzGetCurrentFileInfo64(zip, &info, name, sizeof(name), NULL, 0, NULL, 0) == UNZ_OK;
        const bool bootstrap = !strcmp(name, "bootstrap.bin");
        if (!ok || (!bootstrap && strncmp(name, Folder, strlen(Folder)))) continue;
        const char* relative = bootstrap ? BOOTSTRAP_FILE : name + strlen(Prefix);
        if (name[strlen(name) - 1] == '/') continue;
        ok = info.size_filename < strlen(Prefix) + MAX_NAME && files->count < MAX_FILES &&
            safeName(relative);
        if (!ok) break;
        char path[MAX_PATH_LENGTH];
        snprintf(path, sizeof(path), "%s/%s", NEW_FOLDER, relative);
        progress("Unpacking", relative, (float)i / (float)global.number_entry);
        ok = unpackFile(zip, path, buffer);
        if (ok) strcpy(files->names[files->count++], relative);
    }
    free(buffer);
    if (zip) unzClose(zip);
    return ok;
}

static bool hasFile(const FileList* files, const char* name) {
    for (unsigned i = 0; i < files->count; i++)
        if (!strcmp(files->names[i], name)) return true;
    return false;
}

static void filePaths(const FileList* files, unsigned index, char* source, char* target,
                      char* backup) {
    snprintf(source, MAX_PATH_LENGTH, "%s/%s", NEW_FOLDER, files->names[index]);
    snprintf(target, MAX_PATH_LENGTH, "%s/%s", SD_ROOT, files->names[index]);
    snprintf(backup, MAX_PATH_LENGTH, "%s/%u", OLD_FOLDER, index);
}

/// Moves the unpacked files into place. A failure puts the old ones back.
static bool installFiles(const FileList* files, UpdateProgress progress) {
    char source[MAX_PATH_LENGTH], target[MAX_PATH_LENGTH], backup[MAX_PATH_LENGTH];
    if (!makeParents(OLD_FOLDER "/0")) return false;
    unsigned done = 0;
    bool ok = true;
    for (; ok && done < files->count; done++) {
        filePaths(files, done, source, target, backup);
        progress("Installing", files->names[done], (float)done / (float)files->count);
        ok = makeParents(target) && (!fileExists(target) || !rename(target, backup)) &&
            !rename(source, target);
    }
    while (!ok && done) {
        filePaths(files, --done, source, target, backup);
        if (fileExists(backup)) {
            unlink(target);
            rename(backup, target);
        } else if (!fileExists(source)) {
            // It was new, and is in place.
            unlink(target);
        }
    }
    return ok;
}

static bool unpackAndInstall(const char* zip_path, UpdateProgress progress,
                             void (*before_install)(void), UpdateInfo* info) {
    static FileList files;
    files.count = 0;
    if (!unpackZip(zip_path, &files, progress)) {
        snprintf(info->error, sizeof(info->error), "The release could not be unpacked. "
                 "The zip is damaged, or the SD card is full.");
        return false;
    }
    char version[64];
    int hen_reload = 0;
    if (!hasFile(&files, HEN_FILE) || !hasFile(&files, SYSTEM_FILE) ||
        !readSystemFile(NEW_FOLDER "/" SYSTEM_FILE, version, sizeof(version), &hen_reload) ||
        strcmp(version, info->version)) {
        snprintf(info->error, sizeof(info->error), "The zip is not a kaiHEN release.");
        return false;
    }
    if (hen_reload != HEN_RELOAD_VERSION) {
        snprintf(info->error, sizeof(info->error),
                 "kaiHEN %s cannot be reloaded without a restart, so it was not installed.",
                 info->version);
        return false;
    }
    // The version file last: after a power cut the update is offered again.
    for (unsigned i = 0; i + 1 < files.count; i++) {
        if (strcmp(files.names[i], SYSTEM_FILE)) continue;
        strcpy(files.names[i], files.names[files.count - 1]);
        strcpy(files.names[files.count - 1], SYSTEM_FILE);
    }
    before_install();
    if (!installFiles(&files, progress)) {
        snprintf(info->error, sizeof(info->error),
                 "The files could not be replaced. The old ones were put back.");
        return false;
    }
    return true;
}

/// Reads the version in the name of a release zip. A browser may have added to
/// it, as in "kaiHEN-20261201.1 (1).zip".
static bool zipVersion(const char* name, char* version, size_t size) {
    static const char Start[] = "kaiHEN-";
    const size_t length = strlen(name);
    if (length < 4 || strcasecmp(name + length - 4, ".zip") ||
        strncasecmp(name, Start, strlen(Start))) return false;
    name += strlen(Start);
    size_t used = strspn(name, "0123456789");
    if (name[used] == '.') {
        const size_t number = strspn(name + used + 1, "0123456789");
        if (number) used += 1 + number;
    }
    unsigned long date, number;
    if (used >= size || !strchr(". (", name[used])) return false;
    memcpy(version, name, used);
    version[used] = '\0';
    return parseVersion(version, &date, &number);
}

/// What updateCheck and updateFindZip found.
static Release g_release;
static char g_zip_path[MAX_PATH_LENGTH];

UpdateResult updateCheck(const char* server, UpdateProgress progress, UpdateInfo* info) {
    memset(info, 0, sizeof(*info));
    progress("Checking for an update", "", -1);
    char url[512];
    snprintf(url, sizeof(url), "%s/repos/" REPOSITORY "/releases/latest", server);
    TextBuffer answer = {0};
    bool ok = httpGet(url, appendText, &answer, info->error, sizeof(info->error));
    if (ok && (!answer.text || !parseRelease(answer.text, &g_release))) {
        snprintf(info->error, sizeof(info->error), "The server's answer names no kaiHEN release.");
        ok = false;
    }
    free(answer.text);
    if (!ok) return UpdateResult_Failed;

    strcpy(info->version, g_release.tag);
    info->megabytes = (double)g_release.size / 1e6;
    char installed[64];
    updateInstalledVersion(installed, sizeof(installed));
    return isNewer(g_release.tag, installed) ? UpdateResult_Available : UpdateResult_Current;
}

UpdateResult updateInstall(UpdateProgress progress, void (*before_install)(void),
                           UpdateInfo* info) {
    removeTree(WORK_FOLDER);
    const bool ok = downloadZip(&g_release, progress, info->error, sizeof(info->error)) &&
        unpackAndInstall(ZIP_FILE, progress, before_install, info);
    progress("Cleaning up", "", -1);
    removeTree(WORK_FOLDER);
    return ok ? UpdateResult_Installed : UpdateResult_Failed;
}

UpdateResult updateFindZip(UpdateInfo* info) {
    memset(info, 0, sizeof(*info));
    DIR* folder = opendir(SD_ROOT "/");
    struct dirent* entry;
    while (folder && (entry = readdir(folder))) {
        char version[sizeof(info->version)], path[MAX_PATH_LENGTH];
        struct stat file;
        // macOS puts a "._" file beside each one it copies; its name does not match.
        if (!zipVersion(entry->d_name, version, sizeof(version)) ||
            (info->version[0] && !isNewer(version, info->version))) continue;
        snprintf(path, sizeof(path), "%s/%s", SD_ROOT, entry->d_name);
        if (stat(path, &file) || !S_ISREG(file.st_mode)) continue;
        strcpy(info->version, version);
        strcpy(g_zip_path, path);
    }
    if (folder) closedir(folder);
    if (!info->version[0]) return UpdateResult_NoZip;
    char installed[64];
    updateInstalledVersion(installed, sizeof(installed));
    info->older = isNewer(installed, info->version);
    return UpdateResult_Available;
}

UpdateResult updateInstallZip(UpdateProgress progress, void (*before_install)(void),
                              UpdateInfo* info) {
    removeTree(WORK_FOLDER);
    const bool ok = unpackAndInstall(g_zip_path, progress, before_install, info);
    progress("Cleaning up", "", -1);
    removeTree(WORK_FOLDER);
    if (ok) info->zip_kept = unlink(g_zip_path) != 0;
    return ok ? UpdateResult_Installed : UpdateResult_Failed;
}

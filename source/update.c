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
/// A folder inside a zip, and a file in it.
#define MAX_ENTRY_NAME (2 * MAX_NAME)
#define MAX_SYSTEM_FILE 0x10000
#define MAX_ZIPS 64
/// A zip with more files is something else, such as a copy of an SD card.
#define MAX_ZIP_ENTRIES 4096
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
    char* text = calloc(1, MAX_SYSTEM_FILE);
    if (text) text[fread(text, 1, MAX_SYSTEM_FILE - 1, file)] = '\0';
    fclose(file);
    return text;
}

/// Reads the text of a system.json.
static bool parseSystem(const char* text, char* version, size_t size, int* hen_reload) {
    json_object* root = json_tokener_parse(text);
    json_object* value = NULL;
    const bool found = json_object_object_get_ex(root, "version", &value) &&
        json_object_is_type(value, json_type_string);
    if (found) snprintf(version, size, "%s", json_object_get_string(value));
    *hen_reload = json_object_object_get_ex(root, "hen_reload", &value)
        ? json_object_get_int(value) : 0;
    json_object_put(root);
    return found;
}

static bool readSystemFile(const char* path, char* version, size_t size, int* hen_reload) {
    char* text = readText(path);
    const bool found = text && parseSystem(text, version, size, hen_reload);
    free(text);
    return found;
}

void updateInstalledVersion(char* version, size_t size) {
    int hen_reload = 0;
    if (!readSystemFile(SD_ROOT "/" SYSTEM_FILE, version, size, &hen_reload))
        snprintf(version, size, "unknown");
}

bool updateCanReload(void) {
    char version[64];
    int hen_reload = 0;
    return !readSystemFile(SD_ROOT "/" SYSTEM_FILE, version, sizeof(version), &hen_reload) ||
        hen_reload == HEN_RELOAD_VERSION;
}

//-----------------------------------------------------------------------------
// The latest release
//-----------------------------------------------------------------------------

/// The parts of a version, the most significant first. Releases before 1.0.0
/// had a date: 20261201.1 is {0, 20261201, 1, 0}, and 1.0.2 is {1, 1, 0, 2}.
/// So every date is older than every version with three numbers.
typedef struct {
    unsigned long parts[4];
} Version;

static bool parseVersion(const char* text, Version* version) {
    unsigned long numbers[3] = {0};
    const size_t first = strspn(text, "0123456789");
    unsigned count = 0;
    for (const char* at = text;; at++) {
        const size_t digits = strspn(at, "0123456789");
        if (!digits || digits > 9 || count == 3) return false;
        numbers[count++] = strtoul(at, NULL, 10);
        at += digits;
        if (!*at) break;
        if (*at != '.') return false;
    }
    if (count == 3)
        *version = (Version){{1, numbers[0], numbers[1], numbers[2]}};
    else if (first == 8)
        *version = (Version){{0, numbers[0], numbers[1], 0}};
    else
        return false;
    return true;
}

static bool isNewer(const char* latest, const char* installed) {
    Version new_version, old_version;
    if (!parseVersion(latest, &new_version)) return false;
    // A build without a release's version.
    if (!parseVersion(installed, &old_version)) return true;
    for (unsigned i = 0; i < 4; i++)
        if (new_version.parts[i] != old_version.parts[i])
            return new_version.parts[i] > old_version.parts[i];
    return false;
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
    Version version;
    snprintf(release->tag, sizeof(release->tag), "%s", getString(root, "tag_name"));
    bool found = false;
    if (parseVersion(release->tag, &version) &&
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

static bool hasFile(const FileList* files, const char* name) {
    for (unsigned i = 0; i < files->count; i++)
        if (!strcmp(files->names[i], name)) return true;
    return false;
}

/// Whether the entry is the bootstrap.bin beside the folder, as in a release,
/// or in it.
static bool isBootstrap(const char* name, const char* folder) {
    size_t inside = strlen(folder);
    size_t beside = inside ? inside - 1 : 0;
    while (beside && folder[beside - 1] != '/') beside--;
    return (!strncmp(name, folder, inside) && !strcmp(name + inside, "bootstrap.bin")) ||
        (!strncmp(name, folder, beside) && !strcmp(name + beside, "bootstrap.bin"));
}

/// Unpacks kaiHEN itself into NEW_FOLDER: the kaihen/ folder in the zip's given
/// folder, and bootstrap.bin. hbmenu and OunceShell, which a release also has,
/// stay as the user has them.
static bool unpackZip(const char* zip_path, const char* folder, FileList* files,
                      UpdateProgress progress) {
    static const char Kaihen[] = "kaihen/";
    const size_t prefix = strlen(folder);
    unzFile zip = unzOpen64(zip_path);
    char* buffer = malloc(COPY_SIZE);
    unz_global_info64 global;
    bool ok = zip && buffer && unzGetGlobalInfo64(zip, &global) == UNZ_OK;
    for (uint64_t i = 0; ok && i < global.number_entry; i++) {
        char name[MAX_ENTRY_NAME] = "";
        unz_file_info64 info;
        ok = (i ? unzGoToNextFile(zip) : unzGoToFirstFile(zip)) == UNZ_OK &&
            unzGetCurrentFileInfo64(zip, &info, name, sizeof(name) - 1, NULL, 0, NULL, 0) == UNZ_OK;
        const bool bootstrap = isBootstrap(name, folder);
        if (!ok || (!bootstrap && (strncmp(name, folder, prefix) ||
                                   strncmp(name + prefix, Kaihen, strlen(Kaihen))))) continue;
        const char* relative = bootstrap ? BOOTSTRAP_FILE : name + prefix;
        // A zip can have bootstrap.bin in both places.
        if (name[strlen(name) - 1] == '/' ||
            (!strcmp(relative, BOOTSTRAP_FILE) && hasFile(files, relative))) continue;
        ok = info.size_filename < sizeof(name) - 1 && strlen(relative) < MAX_NAME &&
            files->count < MAX_FILES && safeName(relative);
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

static bool unpackAndInstall(const char* zip_path, const char* folder, UpdateProgress progress,
                             void (*before_install)(void), UpdateInfo* info) {
    static FileList files;
    files.count = 0;
    if (!unpackZip(zip_path, folder, &files, progress)) {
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
    if (hen_reload != HEN_RELOAD_VERSION && !info->no_reload) {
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

/// What updateCheck found.
static Release g_release;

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
        unpackAndInstall(ZIP_FILE, "sdcard/", progress, before_install, info);
    progress("Cleaning up", "", -1);
    removeTree(WORK_FOLDER);
    return ok ? UpdateResult_Installed : UpdateResult_Failed;
}

//-----------------------------------------------------------------------------
// Zips on the SD card
//-----------------------------------------------------------------------------

static UpdateZip g_zips[MAX_ZIPS];

/// Reads the version from the zip's current file, its system.json.
static bool readZipVersion(unzFile zip, UpdateZip* out) {
    char* text = calloc(1, MAX_SYSTEM_FILE);
    if (!text || unzOpenCurrentFile(zip) != UNZ_OK) {
        free(text);
        return false;
    }
    int used = 0, size = 0;
    while (used < MAX_SYSTEM_FILE - 1 &&
           (size = unzReadCurrentFile(zip, text + used, (unsigned)(MAX_SYSTEM_FILE - 1 - used))) > 0)
        used += size;
    const bool read = unzCloseCurrentFile(zip) == UNZ_OK && size >= 0;
    int hen_reload = 0;
    const bool found = read && parseSystem(text, out->version, sizeof(out->version), &hen_reload);
    free(text);
    out->no_reload = hen_reload != HEN_RELOAD_VERSION;
    return found;
}

/// Looks for a folder with kaihen/system.json and HEN, wherever the zip has it.
static bool inspectZip(const char* path, UpdateZip* out) {
    unzFile zip = unzOpen64(path);
    unz_global_info64 global;
    bool found = false;
    bool ok = zip && unzGetGlobalInfo64(zip, &global) == UNZ_OK &&
        global.number_entry <= MAX_ZIP_ENTRIES;
    for (uint64_t i = 0; ok && !found && i < global.number_entry; i++) {
        char name[MAX_ENTRY_NAME] = "";
        unz64_file_pos position;
        ok = (i ? unzGoToNextFile(zip) : unzGoToFirstFile(zip)) == UNZ_OK &&
            unzGetCurrentFileInfo64(zip, NULL, name, sizeof(name) - 1, NULL, 0, NULL, 0) == UNZ_OK;
        const size_t length = strlen(name), end = strlen(SYSTEM_FILE);
        if (!ok || length < end || strcmp(name + length - end, SYSTEM_FILE)) continue;
        const size_t folder = length - end;
        if (folder >= sizeof(out->folder) || (folder && name[folder - 1] != '/')) continue;
        memcpy(out->folder, name, folder);
        out->folder[folder] = '\0';
        strcpy(name + folder, HEN_FILE);
        ok = unzGetFilePos64(zip, &position) == UNZ_OK;
        const bool hen = ok && unzLocateFile(zip, name, 1) == UNZ_OK;
        ok = ok && unzGoToFilePos64(zip, &position) == UNZ_OK;
        found = ok && hen && readZipVersion(zip, out);
    }
    if (zip) unzClose(zip);
    return found;
}

const UpdateZip* updateFindZips(UpdateProgress progress, unsigned* count) {
    static UpdateZip zip;
    char installed[64];
    Version version;
    updateInstalledVersion(installed, sizeof(installed));
    *count = 0;
    progress("Looking for kaiHEN zips", "", -1);
    DIR* folder = opendir(SD_ROOT "/");
    struct dirent* entry;
    while (folder && (entry = readdir(folder))) {
        const size_t length = strlen(entry->d_name);
        char path[MAX_PATH_LENGTH];
        struct stat file;
        memset(&zip, 0, sizeof(zip));
        // macOS puts a "._" file beside each one it copies.
        if (length < 4 || length >= sizeof(zip.name) || entry->d_name[0] == '.' ||
            strcasecmp(entry->d_name + length - 4, ".zip")) continue;
        snprintf(path, sizeof(path), "%s/%s", SD_ROOT, entry->d_name);
        if (stat(path, &file) || !S_ISREG(file.st_mode)) continue;
        progress("Looking for kaiHEN zips", entry->d_name, -1);
        if (!inspectZip(path, &zip)) continue;
        strcpy(zip.name, entry->d_name);
        zip.megabytes = (double)file.st_size / 1e6;
        zip.installed = !strcmp(zip.version, installed);
        zip.older = parseVersion(zip.version, &version) && isNewer(installed, zip.version);
        unsigned at = *count;
        while (at && isNewer(zip.version, g_zips[at - 1].version)) at--;
        if (at == MAX_ZIPS) continue;
        if (*count < MAX_ZIPS) (*count)++;
        memmove(&g_zips[at + 1], &g_zips[at], (*count - at - 1) * sizeof(zip));
        g_zips[at] = zip;
    }
    if (folder) closedir(folder);
    for (unsigned i = 0; i < *count; i++)
        g_zips[i].latest = parseVersion(g_zips[i].version, &version) &&
            !isNewer(g_zips[0].version, g_zips[i].version);
    return g_zips;
}

UpdateResult updateInstallZip(const UpdateZip* zip, bool delete_zip, UpdateProgress progress,
                              void (*before_install)(void), UpdateInfo* info) {
    memset(info, 0, sizeof(*info));
    strcpy(info->version, zip->version);
    info->no_reload = zip->no_reload;
    char path[MAX_PATH_LENGTH];
    snprintf(path, sizeof(path), "%s/%s", SD_ROOT, zip->name);
    removeTree(WORK_FOLDER);
    const bool ok = unpackAndInstall(path, zip->folder, progress, before_install, info);
    progress("Cleaning up", "", -1);
    removeTree(WORK_FOLDER);
    if (ok && delete_zip) info->zip_left = unlink(path) != 0;
    return ok ? UpdateResult_Installed : UpdateResult_Failed;
}

#include "mainloop.h"
#include "volume_backend.h"
#include "porting.h" // signal_handler_killstatus
#include <emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/wasmfs.h>
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <emsocketctl.h>

#include <cstring>
#include <exception>

#include <sys/types.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>

// libarchive
#include <archive.h>
#include <archive_entry.h>

// Root of the Luanti tree. RUN_IN_PLACE derives both path_share and path_user
// from it (see getCurrentExecPath in porting.cpp), so everything the game reads
// or writes lives below this point.
//
// When persistent storage is enabled, this is where OPFS is mounted, which
// makes worlds, minetest.conf, the cache and any content installed from
// ContentDB survive a page reload. Otherwise it is an ordinary in-memory
// directory and everything is lost when the tab closes.
//
// The OPFS backend is rooted at the OPFS directory of the same name rather
// than at the OPFS root (see emsdk_wasmfs_opfs_subdir.patch), so paths in
// persistent storage are the paths below.
#define LUANTI_ROOT "/luanti"

// Bookkeeping for installed packs. Inside LUANTI_ROOT so that it persists
// alongside the files it describes.
#define PACK_DB_DIR LUANTI_ROOT "/.packs"

// Where Luanti keeps its worlds. RUN_IN_PLACE makes LUANTI_ROOT path_user, and
// this is the only place getAvailableWorlds() looks. Mirrors WORLDS_DIR in
// launcher.js.
#define WORLDS_DIR LUANTI_ROOT "/worlds"

// Where Luanti looks for games. RUN_IN_PLACE makes LUANTI_ROOT path_user, and
// getAvailableGamePaths() lists the directories below this one. A game pack
// unpacks into here, and so does a game installed from a dropped zip.
#define GAMES_DIR LUANTI_ROOT "/games"

extern "C" {
    EMSCRIPTEN_KEEPALIVE
    void emloop_set_pointerlock(int want);

    // Choose the storage backend. Must be called (exactly once) before any
    // pack is installed. Answers asynchronously with emloop_fs_ready().
    // `mode`: 0 = memory, 1 = OPFS (one OPFS file per file), 2 = volume (one
    // SQLite database in a single OPFS file; see volume_backend.cpp).
    // Answers with emloop_fs_failed() instead if that storage is unusable.
    EMSCRIPTEN_KEEPALIVE
    void emloop_init_fs(int mode);

    // Reads up to `cap` bytes of `path` into `buf`. Returns the length read,
    // or -1. For the page, which cannot see inside the volume.
    EMSCRIPTEN_KEEPALIVE
    int emloop_read_small_file(const char *path, char *buf, int cap);

    // Takes ownership of `data`, which must come from malloc().
    // Answers asynchronously with emloop_pack_installed().
    EMSCRIPTEN_KEEPALIVE
    void emloop_install_pack(const char *name, const char *version, void *data, size_t size);

    // Delete everything a pack installed, and stop counting it as installed.
    // Answers asynchronously with emloop_pack_removed().
    EMSCRIPTEN_KEEPALIVE
    void emloop_remove_pack(const char *name);

    // Add up how much space something is taking in persistent storage. `kind`
    // is "pack" or "world". Answers asynchronously with emloop_usage_result().
    EMSCRIPTEN_KEEPALIVE
    void emloop_disk_usage(const char *kind, const char *name);

    // Delete a saved world and everything in it.
    // Answers asynchronously with emloop_world_deleted().
    EMSCRIPTEN_KEEPALIVE
    void emloop_delete_world(const char *name);

    // Pack a saved world into a zip archive, for the player to keep.
    // Answers asynchronously with emloop_world_zipped().
    EMSCRIPTEN_KEEPALIVE
    void emloop_zip_world(const char *name);

    // Install a world or a game from a zip archive. `kind` is "world" or
    // "game"; `name` is the directory it is installed as; `prefix` is the
    // folder inside the archive that holds it, empty when the archive is that
    // folder itself; `count` is how many entries the launcher found below that
    // prefix, which how far along the unpacking is is measured against.
    // Whatever is already installed under that name is deleted first.
    //
    // Takes ownership of `data`, which must come from malloc().
    // Answers asynchronously with emloop_zip_installed().
    EMSCRIPTEN_KEEPALIVE
    void emloop_install_zip(const char *kind, const char *name,
                            const char *prefix, size_t count,
                            void *data, size_t size);

    EMSCRIPTEN_KEEPALIVE
    void emloop_invoke_main(int argc, char* argv[]);

    // Ask the game to shut down, equivalent to Ctrl-C.
    EMSCRIPTEN_KEEPALIVE
    void emloop_request_exit();

    // Merge settings into minetest.conf. Keys in `defaults` are only written
    // when the file does not have them yet, so that what the player changed
    // in-game survives; keys in `overrides` replace whatever is there.
    EMSCRIPTEN_KEEPALIVE
    void emloop_set_conf(const char *defaults, const char *overrides);

    // Keys pressed in the page's terminal, as the bytes a tty would deliver.
    // See the terminal section below.
    EMSCRIPTEN_KEEPALIVE
    void emloop_terminal_input(const char *data, int len);

    // How big the terminal is now, in character cells. What a SIGWINCH would
    // otherwise announce.
    EMSCRIPTEN_KEEPALIVE
    void emloop_terminal_resize(int cols, int rows);
}

namespace emloop_private {
    pthread_t mainThreadId;

    // Filesystem work is done on main's worker thread rather than in the
    // browser thread that calls the emloop_* entry points. OPFS requires it:
    // WasmFS proxies every operation to a dedicated worker and blocks until it
    // answers, which the browser thread must stay free to relay.
    std::mutex queue_mutex;
    std::condition_variable queue_cond;
    std::deque<std::function<void()>> queue;

    bool main_requested = false;
    int main_argc = 0;
    char **main_argv = nullptr;

    // Whether LUANTI_ROOT is backed by OPFS.
    bool persistent = false;

    void post(std::function<void()> work) {
        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            queue.push_back(std::move(work));
        }
        queue_cond.notify_one();
    }
};

using namespace emloop_private;

static std::atomic<bool> wantPointerLock{false};
static bool havePointerLock = false;

EM_BOOL report_pointerlockchange(int eventType, const EmscriptenPointerlockChangeEvent *pointerlockChangeEvent, void *userData) {
    bool isActive = pointerlockChangeEvent->isActive ? true : false;
    if (havePointerLock != isActive) {
      std::cout << "PointerLockChange: isActive=" << isActive << std::endl;
      havePointerLock = isActive;
    }
    return 0;
}

EM_BOOL report_pointerlockerror(int eventType, const void *reserved, void *userData) {
    std::cout << "PointerLockError!" << std::endl;
    return 0;
}

// This is called from main's worker thread.
void emloop_set_pointerlock(int want) {
    wantPointerLock.store(want);
    if (!want) {
        emscripten_exit_pointerlock();
    }
}

static EM_BOOL on_key(
    int event_type,
    const EmscriptenKeyboardEvent* event,
    void* user_data) {

    bool isEscape = (strcmp(event->code, "Escape") == 0);

    bool want = wantPointerLock.load();
    if (havePointerLock && !want) {
        emscripten_exit_pointerlock();
    } else if (!havePointerLock && want && !isEscape) {
        emscripten_request_pointerlock("#canvas", false);
    }
    return EM_FALSE;
}

static EM_BOOL on_mouse(
    int event_type,
    const EmscriptenMouseEvent* event,
    void* user_data) {

    bool want = wantPointerLock.load();
    if (havePointerLock && !want) {
        emscripten_exit_pointerlock();
    } else if (!havePointerLock && want) {
        emscripten_request_pointerlock("#canvas", false);
    }
    return EM_FALSE;
}

void emloop_init() {
    mainThreadId = pthread_self();
}

static std::string pathjoin(std::string a, std::string b) {
    if (a.size() > 0 && a[a.size() - 1] == '/') {
        return a + b;
    }
    return a + "/" + b;
}

static std::string spaces(size_t count)
{
    return std::string(count, ' ');
}

static void
debug_list_directory(std::string abspath, size_t depth)
{
    if (depth == 0) {
        std::cout << "Listing directory: " << abspath << std::endl;
    }
    struct dirent *ent;
    DIR *d = opendir(abspath.c_str());
    if (!d) {
        std::cout << "opendir(" << abspath << ") failed: " << strerror(errno) << std::endl;
        return;
    }
    while ((ent = readdir(d)) != NULL) {
        struct stat st;
        std::string childpath = ent->d_name;
        if (childpath == "." || childpath == "..") continue;
        std::string abschildpath = pathjoin(abspath, childpath);
        if (lstat(abschildpath.c_str(), &st) == -1) {
            std::cout << "lstat failed on " << abschildpath << std::endl;
            continue;
        }
        std::cout << spaces(depth * 2 + 2) << childpath;
        if (S_ISDIR(st.st_mode)) {
            std::cout << std::endl;
            debug_list_directory(abschildpath, depth + 1);
        } else if (S_ISREG(st.st_mode)) {
            std::cout << " (" << st.st_size << " bytes)" << std::endl;
        } else {
            std::cout << " (unknown type)" << std::endl;
        }
    }
    closedir(d);
}

/////////////////////////////////////////////////////////////////////////////
// Small filesystem helpers
/////////////////////////////////////////////////////////////////////////////

static bool readWholeFile(const std::string &path, std::string &out) {
    std::ifstream is(path, std::ifstream::binary);
    if (!is)
        return false;
    std::ostringstream ss;
    ss << is.rdbuf();
    out = ss.str();
    return true;
}

static bool writeWholeFile(const std::string &path, const std::string &data) {
    std::ofstream os(path, std::ofstream::binary | std::ofstream::trunc);
    if (!os)
        return false;
    os.write(data.data(), data.size());
    os.close();
    return os.good();
}

static bool makeDirs(const std::string &path) {
    for (size_t i = 1; i <= path.size(); i++) {
        if (i != path.size() && path[i] != '/')
            continue;
        std::string sub = path.substr(0, i);
        if (mkdir(sub.c_str(), 0777) != 0 && errno != EEXIST)
            return false;
    }
    return true;
}

// Turn an archive entry path ("./luanti/builtin/init.lua") into the absolute
// path it is extracted to. The extractor runs with the working directory set
// to "/" (see do_init_fs).
static std::string entryAbsolutePath(const std::string &p) {
    std::string r = p;
    while (r.size() >= 2 && r[0] == '.' && r[1] == '/')
        r.erase(0, 2);
    if (r.empty() || r[0] != '/')
        r = "/" + r;
    while (r.size() > 1 && r.back() == '/')
        r.pop_back();
    return r;
}

static bool insideLuantiRoot(const std::string &abspath) {
    static const std::string prefix = LUANTI_ROOT "/";
    return abspath.compare(0, prefix.size(), prefix) == 0;
}

/////////////////////////////////////////////////////////////////////////////
// Storage backend
/////////////////////////////////////////////////////////////////////////////

// OPFS is only usable if the browser exposes createSyncAccessHandle, which is
// only available to workers. This runs in main's worker, so the check is
// meaningful; the launcher has already verified from the page that the origin
// private file system can actually be opened.
static bool opfsUsableHere() {
    return EM_ASM_INT({
        try {
            return (typeof FileSystemFileHandle !== 'undefined' &&
                    typeof FileSystemFileHandle.prototype.createSyncAccessHandle === 'function' &&
                    typeof navigator !== 'undefined' &&
                    navigator.storage &&
                    typeof navigator.storage.getDirectory === 'function') ? 1 : 0;
        } catch (e) {
            return 0;
        }
    }) != 0;
}

// Mounts the storage the page asked for at LUANTI_ROOT, or reports why it
// could not. There is no fallback: a player who asked for persistent storage
// and silently got memory would lose their worlds without warning.
static void do_init_fs(int mode) {
    // Packs are extracted relative to the working directory.
    chdir("/");

    std::string error;
    const char *kind = nullptr;
    if (mode == 0) {
        if (mkdir(LUANTI_ROOT, 0777) != 0 && errno != EEXIST)
            error = std::string("could not create " LUANTI_ROOT ": ") + strerror(errno);
        kind = "memory (not persistent)";
    } else if (mode == 1) {
        if (!opfsUsableHere()) {
            error = "this browser does not let workers use the origin private file system";
        } else {
            backend_t backend = wasmfs_create_opfs_backend();
            if (!backend)
                error = "could not create the OPFS backend";
            else if (wasmfs_create_directory(LUANTI_ROOT, 0777, backend) != 0)
                error = "could not mount OPFS at " LUANTI_ROOT;
        }
        kind = "OPFS, one file per file (persistent)";
    } else if (mode == 2) {
        volume_mount(LUANTI_ROOT, error);
        kind = "a volume in OPFS (persistent)";
    } else {
        error = "unknown storage mode " + std::to_string(mode);
    }

    if (!error.empty()) {
        std::cout << "emloop_init_fs: " << error << std::endl;
        MAIN_THREAD_EM_ASM({
            emloop_fs_failed(UTF8ToString($0));
        }, error.c_str());
        return;
    }
    persistent = (mode != 0);
    std::cout << "emloop_init_fs: " LUANTI_ROOT " is backed by " << kind << std::endl;
    MAIN_THREAD_EM_ASM({
        emloop_fs_ready($0);
    }, persistent ? 1 : 0);
}

void emloop_init_fs(int mode) {
    post([mode]() { do_init_fs(mode); });
}

int emloop_read_small_file(const char *path, char *buf, int cap) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    int n = (int)fread(buf, 1, cap, f);
    fclose(f);
    return n;
}

/////////////////////////////////////////////////////////////////////////////
// Pack installation
/////////////////////////////////////////////////////////////////////////////

static std::string packMetaPath(const std::string &name, const char *suffix) {
    return std::string(PACK_DB_DIR "/") + name + suffix;
}

// A pack name ends up in a file name, so keep it to something harmless.
static bool validPackName(const std::string &name) {
    if (name.empty() || name.size() > 64 || name[0] == '.' || name[0] == '-')
        return false;
    for (char c : name) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok)
            return false;
    }
    return true;
}

static void notifyPackRemoveProgress(const std::string &name, double fraction) {
    MAIN_THREAD_EM_ASM({
        emloop_pack_remove_progress(UTF8ToString($0), $1);
    }, name.c_str(), fraction);
}

// Delete what a previous version of this pack left behind, so that files
// dropped upstream do not linger in persistent storage. Only paths recorded in
// the pack's own manifest are touched, so worlds and content the player
// installed are left alone.
//
// With `report`, the launcher is kept posted on how much of the manifest has
// been worked through, which an uninstall shows to the player.
static void removeInstalledFiles(const std::string &name, bool report) {
    std::string manifest;
    if (!readWholeFile(packMetaPath(name, ".files"), manifest))
        return;

    std::vector<std::string> files;
    std::vector<std::string> dirs;
    std::istringstream is(manifest);
    std::string line;
    while (std::getline(is, line)) {
        if (line.size() < 3 || line[1] != ' ')
            continue;
        const char kind = line[0];
        std::string path = line.substr(2);
        if (!insideLuantiRoot(path))
            continue;
        if (kind == 'D') {
            dirs.push_back(path);
        } else {
            files.push_back(path);
        }
    }

    // Deepest first, so that a directory is empty by the time it is reached.
    // rmdir fails harmlessly on anything that still holds files.
    std::sort(dirs.begin(), dirs.end(), [](const std::string &a, const std::string &b) {
        return a.size() > b.size();
    });

    const size_t total = files.size() + dirs.size();
    size_t done = 0;
    int reported = 0;
    // Deleting from OPFS is slow enough to be worth watching.
    const auto step = [&]() {
        done++;
        if (!report || total == 0)
            return;
        int pct = (int)((100 * done) / total);
        if (pct >= reported + 2) {
            reported = pct;
            notifyPackRemoveProgress(name, pct / 100.0);
        }
    };

    for (const std::string &path : files) {
        unlink(path.c_str());
        step();
    }
    for (const std::string &dir : dirs) {
        if (dir != PACK_DB_DIR)
            rmdir(dir.c_str());
        step();
    }
}

static int
copy_data(struct archive *ar, struct archive *aw)
{
    int r;
    const void *buff;
    size_t size;
    la_int64_t offset;

    for (;;) {
        r = archive_read_data_block(ar, &buff, &size, &offset);
        if (r == ARCHIVE_EOF)
            return ARCHIVE_OK;
        if (r < ARCHIVE_OK)
            return r;
        r = archive_write_data_block(aw, buff, size, offset);
        if (r < ARCHIVE_OK) {
            std::cout << "copy_data: " << archive_error_string(aw) << std::endl;
            return r;
        }
    }
}

static void notifyPackProgress(const std::string &name, double fraction) {
    MAIN_THREAD_EM_ASM({
        emloop_pack_progress(UTF8ToString($0), $1);
    }, name.c_str(), fraction);
}

// Adapted from https://github.com/libarchive/libarchive/wiki/Examples#a-complete-extractor
//
// Every path extracted below LUANTI_ROOT is appended to `manifest` so that the
// next version of the pack can clean up after this one.
static bool extract_archive(struct archive *a, const std::string &name, size_t total,
                            std::string &manifest)
{
    struct archive *ext = archive_write_disk_new();
    archive_write_disk_set_options(ext, ARCHIVE_EXTRACT_PERM);
    archive_write_disk_set_standard_lookup(ext);
    // Unpacking into OPFS takes a few seconds the first time, so keep the
    // launcher's progress bar moving. How much of the compressed input has been
    // consumed is a good enough stand-in for how much work is left.
    int reported = 0;
    for (;;) {
        if (total) {
            int pct = (int)((100 * archive_filter_bytes(a, -1)) / (la_int64_t)total);
            if (pct >= reported + 2) {
                reported = pct;
                notifyPackProgress(name, pct / 100.0);
            }
        }
        struct archive_entry *entry;
        int r = archive_read_next_header(a, &entry);
        if (r == ARCHIVE_EOF)
            break;
        if (r < ARCHIVE_OK)
            std::cout << "emloop_install_pack: read next header: " << archive_error_string(a) << std::endl;
        if (r < ARCHIVE_WARN) {
            std::cout << "emloop_install_pack: Error while expanding pack" << std::endl;
            return false;
        }
        r = archive_write_header(ext, entry);
        if (r < ARCHIVE_OK)
            std::cout << "emloop_install_pack: write header: " << archive_error_string(a) << std::endl;
        else if (archive_entry_size(entry) > 0) {
            r = copy_data(a, ext);
            if (r < ARCHIVE_OK)
                std::cout << "emloop_install_pack: copy_data failed" << std::endl;
            if (r < ARCHIVE_WARN) {
                std::cout << "emloop_install_pack: copy_data fatal error" << std::endl;
                return false;
            }
        }
        const char *rawpath = archive_entry_pathname(entry);
        if (rawpath) {
            std::string path = entryAbsolutePath(rawpath);
            if (insideLuantiRoot(path)) {
                manifest += (archive_entry_filetype(entry) == AE_IFDIR) ? "D " : "F ";
                manifest += path;
                manifest += '\n';
            }
        }
        r = archive_write_finish_entry(ext);
        if (r < ARCHIVE_OK)
            std::cout << "emloop_install_pack: archive_write_finish_entry: " << archive_error_string(ext) << std::endl;
        if (r < ARCHIVE_WARN) {
            std::cout << "emloop_install_pack: archive_write_finish_entry fatal error" << std::endl;
            return false;
        }
    }
    archive_write_close(ext);
    archive_write_free(ext);
    return true;
}

static bool unpack(const std::string &name, void *data, size_t size, std::string &manifest) {
    struct archive *a = archive_read_new();
    bool ok = false;
    if (archive_read_support_filter_zstd(a) != ARCHIVE_OK) {
        std::cout << "emloop_install_pack failed: zstd not supported" << std::endl;
    } else if (archive_read_support_format_tar(a) != ARCHIVE_OK) {
        std::cout << "emloop_install_pack failed: tar not supported" << std::endl;
    } else if (archive_read_open_memory(a, data, size) != ARCHIVE_OK) {
        std::cout << "emloop_install_pack failed: invalid archive" << std::endl;
    } else if (extract_archive(a, name, size, manifest)) {
        std::cout << "emloop_install_pack: Installed " << name << " successfully" << std::endl;
        ok = true;
    }
    archive_read_close(a);
    archive_read_free(a);
    return ok;
}

static void notifyPackInstalled(const std::string &name) {
    MAIN_THREAD_EM_ASM({
        emloop_pack_installed(UTF8ToString($0));
    }, name.c_str());
}

// `version` identifies the contents of the pack. An empty version means the
// pack is never remembered, which is what packs installing outside
// LUANTI_ROOT (the CA certificate bundle) need.
static void do_install_pack(const std::string &name, const std::string &version,
                            void *data, size_t size) {
    const bool remember = persistent && !version.empty();

    if (remember) {
        std::string installed;
        if (readWholeFile(packMetaPath(name, ".ver"), installed) && installed == version) {
            std::cout << "emloop_install_pack: " << name
                      << " is already installed, skipping" << std::endl;
            notifyPackInstalled(name);
            return;
        }
        // Whatever is on disk is stale. Drop it before laying down the new
        // version, and drop the marker first so that an interrupted install is
        // retried rather than trusted.
        unlink(packMetaPath(name, ".ver").c_str());
        removeInstalledFiles(name, false);
        unlink(packMetaPath(name, ".files").c_str());
    }

    std::string manifest;
    bool ok = unpack(name, data, size, manifest);

    if (remember && ok) {
        if (makeDirs(PACK_DB_DIR) &&
                writeWholeFile(packMetaPath(name, ".files"), manifest)) {
            writeWholeFile(packMetaPath(name, ".ver"), version);
        } else {
            std::cout << "emloop_install_pack: could not record " << name
                      << " as installed; it will be unpacked again next time"
                      << std::endl;
        }
    }
    notifyPackInstalled(name);
}

void emloop_install_pack(const char *name, const char *version, void *data, size_t size) {
    std::string packName(name ? name : "");
    std::string packVersion(version ? version : "");
    if (!validPackName(packName)) {
        std::cout << "emloop_install_pack: rejecting invalid pack name" << std::endl;
        free(data);
        return;
    }
    post([packName, packVersion, data, size]() {
        do_install_pack(packName, packVersion, data, size);
        free(data);
    });
}

static void notifyPackRemoved(const std::string &name, bool ok) {
    MAIN_THREAD_EM_ASM({
        emloop_pack_removed(UTF8ToString($0), $1);
    }, name.c_str(), ok ? 1 : 0);
}

// Undo an install. The marker goes first, so that a removal cut short leaves
// the pack looking uninstalled rather than installed.
//
// This is the module's job rather than the page's: the page can reach the same
// files, but LUANTI_ROOT is mounted here, and deleting underneath a mount
// leaves it looking like the files are still there.
static void do_remove_pack(const std::string &name) {
    if (!persistent) {
        std::cout << "emloop_remove_pack: nothing is stored, so nothing to remove"
                  << std::endl;
        notifyPackRemoved(name, false);
        return;
    }
    std::string installed;
    if (!readWholeFile(packMetaPath(name, ".ver"), installed)) {
        std::cout << "emloop_remove_pack: " << name << " is not installed" << std::endl;
        notifyPackRemoved(name, false);
        return;
    }
    unlink(packMetaPath(name, ".ver").c_str());
    removeInstalledFiles(name, true);
    unlink(packMetaPath(name, ".files").c_str());
    std::cout << "emloop_remove_pack: removed " << name << std::endl;
    notifyPackRemoved(name, true);
}

void emloop_remove_pack(const char *name) {
    std::string packName(name ? name : "");
    if (!validPackName(packName)) {
        std::cout << "emloop_remove_pack: rejecting invalid pack name" << std::endl;
        notifyPackRemoved(packName, false);
        return;
    }
    post([packName]() { do_remove_pack(packName); });
}

/////////////////////////////////////////////////////////////////////////////
// Saved worlds
/////////////////////////////////////////////////////////////////////////////

// A world directory name is chosen by the player, by way of Luanti, so it can
// hold much more than a pack name can. All it ever has to do here is name a
// child of WORLDS_DIR, so anything that could reach further is refused rather
// than cleaned up.
static bool validWorldName(const std::string &name) {
    if (name.empty() || name.size() > 255 || name == "." || name == "..")
        return false;
    // A leading dot would hide the directory, which Luanti never does.
    if (name[0] == '.')
        return false;
    return name.find('/') == std::string::npos &&
           name.find('\\') == std::string::npos;
}

// A world is packed in memory, so how big one can be is a question of how much
// of the heap is going spare next to everything Luanti has already reserved.
// Past this the tab would run out of memory partway through, so it is refused
// with a message instead.
#define ZIP_MAX_BYTES (512ull * 1024 * 1024)

static std::string worldPath(const std::string &name) {
    return std::string(WORLDS_DIR "/") + name;
}

// One file or directory found below the root of a walk.
struct TreeEntry {
    std::string path; // absolute
    std::string rel;  // relative to the root of the walk; empty for the root
    bool isDir;
    off_t size;       // 0 for a directory
};

// Everything at or below `root`, parents before children, or false if `root`
// is not a directory. Anything that is neither a file nor a directory is left
// out: a world holds neither.
//
// The walk is iterative rather than recursive, so that how deeply a world
// nests is not a question of stack space.
static bool collectTree(const std::string &root, std::vector<TreeEntry> &out) {
    struct stat st;
    if (lstat(root.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
        return false;
    // Index of the next entry whose contents are still to be read. Children
    // are appended behind their parent, so walking forward from here reaches
    // every directory exactly once.
    size_t next = out.size();
    out.push_back(TreeEntry{root, std::string(), true, 0});
    for (; next < out.size(); next++) {
        if (!out[next].isDir)
            continue;
        // Taken by value: appending below moves what `out` holds.
        const std::string dirPath = out[next].path;
        const std::string dirRel = out[next].rel;
        DIR *d = opendir(dirPath.c_str());
        if (!d) {
            std::cout << "opendir(" << dirPath << ") failed: " << strerror(errno)
                      << std::endl;
            continue;
        }
        struct dirent *ent;
        while ((ent = readdir(d)) != nullptr) {
            const std::string child = ent->d_name;
            if (child == "." || child == "..")
                continue;
            TreeEntry e;
            e.path = dirPath + "/" + child;
            e.rel = dirRel.empty() ? child : dirRel + "/" + child;
            struct stat cst;
            if (lstat(e.path.c_str(), &cst) != 0)
                continue;
            if (S_ISDIR(cst.st_mode)) {
                e.isDir = true;
                e.size = 0;
            } else if (S_ISREG(cst.st_mode)) {
                e.isDir = false;
                e.size = cst.st_size;
            } else {
                continue;
            }
            out.push_back(e);
        }
        closedir(d);
    }
    return true;
}

// Sizes are reported to the page as doubles: a byte count is well inside what
// one holds exactly, and it is what crosses the EM_ASM boundary unharmed.
static void notifyUsage(const std::string &kind, const std::string &name,
                        double bytes) {
    MAIN_THREAD_EM_ASM({
        emloop_usage_result(UTF8ToString($0), UTF8ToString($1), $2);
    }, kind.c_str(), name.c_str(), bytes);
}

// How much space a world's files take up, or -1 if there is no such world.
static double worldUsage(const std::string &name) {
    std::vector<TreeEntry> tree;
    if (!collectTree(worldPath(name), tree))
        return -1;
    double total = 0;
    for (const TreeEntry &e : tree)
        total += (double)e.size;
    return total;
}

// How much space a pack's files take up, or -1 if it is not installed.
//
// Only what the pack laid down is counted, which is what uninstalling it would
// give back. Worlds and anything the player installed from inside Luanti are
// not part of a pack and are not counted here.
static double packUsage(const std::string &name) {
    std::string manifest;
    if (!readWholeFile(packMetaPath(name, ".files"), manifest))
        return -1;
    double total = 0;
    std::istringstream is(manifest);
    std::string line;
    while (std::getline(is, line)) {
        if (line.size() < 3 || line[0] != 'F' || line[1] != ' ')
            continue;
        struct stat st;
        const std::string path = line.substr(2);
        if (insideLuantiRoot(path) && stat(path.c_str(), &st) == 0 &&
                S_ISREG(st.st_mode))
            total += (double)st.st_size;
    }
    return total;
}

static void do_disk_usage(const std::string &kind, const std::string &name) {
    double bytes = -1;
    // Without persistent storage nothing is stored, so nothing is taking up
    // space and there is no manifest to read either way.
    if (!persistent) {
        bytes = -1;
    } else if (kind == "world") {
        bytes = worldUsage(name);
    } else if (kind == "pack") {
        bytes = packUsage(name);
    }
    notifyUsage(kind, name, bytes);
}

void emloop_disk_usage(const char *kind, const char *name) {
    std::string usageKind(kind ? kind : "");
    std::string usageName(name ? name : "");
    const bool ok = (usageKind == "world") ? validWorldName(usageName)
                  : (usageKind == "pack") ? validPackName(usageName)
                  : false;
    if (!ok) {
        std::cout << "emloop_disk_usage: rejecting " << usageKind << " "
                  << usageName << std::endl;
        notifyUsage(usageKind, usageName, -1);
        return;
    }
    post([usageKind, usageName]() { do_disk_usage(usageKind, usageName); });
}

static void notifyWorldDeleteProgress(const std::string &name, double fraction) {
    MAIN_THREAD_EM_ASM({
        emloop_world_delete_progress(UTF8ToString($0), $1);
    }, name.c_str(), fraction);
}

static void notifyWorldDeleted(const std::string &name, bool ok) {
    MAIN_THREAD_EM_ASM({
        emloop_world_deleted(UTF8ToString($0), $1);
    }, name.c_str(), ok ? 1 : 0);
}

// Delete a saved world and everything in it. Like removing a pack, this is the
// module's job rather than the page's: the page can reach the same files, but
// LUANTI_ROOT is mounted here, and deleting underneath a mount leaves it
// looking like the files are still there.
static void do_delete_world(const std::string &name) {
    const std::string root = worldPath(name);
    std::vector<TreeEntry> tree;
    if (!persistent || !collectTree(root, tree)) {
        std::cout << "emloop_delete_world: no such world: " << name << std::endl;
        notifyWorldDeleted(name, false);
        return;
    }
    // Children come after their parent, so working backwards reaches each
    // directory only once it has been emptied.
    const size_t total = tree.size();
    size_t done = 0;
    int reported = 0;
    for (size_t i = total; i-- > 0; ) {
        if (tree[i].isDir)
            rmdir(tree[i].path.c_str());
        else
            unlink(tree[i].path.c_str());
        done++;
        // Deleting from OPFS is slow enough to be worth watching.
        int pct = (int)((100 * done) / total);
        if (pct >= reported + 2) {
            reported = pct;
            notifyWorldDeleteProgress(name, pct / 100.0);
        }
    }
    struct stat st;
    const bool gone = (lstat(root.c_str(), &st) != 0);
    std::cout << "emloop_delete_world: " << name
              << (gone ? " deleted" : " could not be fully deleted") << std::endl;
    notifyWorldDeleted(name, gone);
}

void emloop_delete_world(const char *name) {
    std::string worldName(name ? name : "");
    if (!validWorldName(worldName)) {
        std::cout << "emloop_delete_world: rejecting invalid world name" << std::endl;
        notifyWorldDeleted(worldName, false);
        return;
    }
    post([worldName]() { do_delete_world(worldName); });
}

static void notifyZipProgress(const std::string &name, double fraction) {
    MAIN_THREAD_EM_ASM({
        emloop_zip_progress(UTF8ToString($0), $1);
    }, name.c_str(), fraction);
}

// Hands the finished archive to the page. A null `data` means the world could
// not be packed.
//
// This blocks until the page has copied the bytes out, which is what lets the
// archive be handed over where it was built instead of being copied into a
// buffer of its own first. At these sizes that second copy is worth avoiding.
static void notifyWorldZipped(const std::string &name, const void *data, size_t size) {
    MAIN_THREAD_EM_ASM({
        emloop_world_zipped(UTF8ToString($0), $1, $2);
    }, name.c_str(), data, (double)size);
}

// Where libarchive's output goes. The archive is handed to the page in one
// piece rather than written anywhere, so it is built up in memory.
static la_ssize_t zipWrite(struct archive *a, void *client_data,
                           const void *buff, size_t length) {
    std::string *out = static_cast<std::string *>(client_data);
    out->append(static_cast<const char *>(buff), length);
    return (la_ssize_t)length;
}

// Pack `tree` into a zip archive in `out`. `totalBytes` is how much file data
// that comes to, which is what the progress reported along the way counts off.
//
// Zip rather than the tar/zstd a pack uses: this one is for the player to keep
// and open with whatever they happen to have.
static bool writeZip(const std::string &name, const std::vector<TreeEntry> &tree,
                     double totalBytes, std::string &out) {
    struct archive *a = archive_write_new();
    if (!a)
        return false;
    bool ok = false;
    if (archive_write_set_format_zip(a) != ARCHIVE_OK) {
        std::cout << "emloop_zip_world: zip is not supported" << std::endl;
    } else if (archive_write_open2(a, &out, nullptr, zipWrite, nullptr,
                                   nullptr) != ARCHIVE_OK) {
        std::cout << "emloop_zip_world: " << archive_error_string(a) << std::endl;
    } else {
        ok = true;
        double done = 0;
        int reported = 0;
        std::vector<char> buf(64 * 1024);
        for (const TreeEntry &e : tree) {
            // Every path is below the world's own directory, so unpacking the
            // archive leaves one folder rather than a scatter of files.
            const std::string entryName = e.rel.empty() ? name : name + "/" + e.rel;
            struct archive_entry *entry = archive_entry_new();
            archive_entry_set_pathname(entry, entryName.c_str());
            archive_entry_set_filetype(entry, e.isDir ? AE_IFDIR : AE_IFREG);
            archive_entry_set_perm(entry, e.isDir ? 0755 : 0644);
            archive_entry_set_size(entry, e.isDir ? 0 : e.size);
            int r = archive_write_header(a, entry);
            archive_entry_free(entry);
            if (r < ARCHIVE_OK)
                std::cout << "emloop_zip_world: write header: "
                          << archive_error_string(a) << std::endl;
            if (r < ARCHIVE_WARN) {
                ok = false;
                break;
            }
            if (e.isDir)
                continue;
            std::ifstream is(e.path, std::ifstream::binary);
            if (!is) {
                std::cout << "emloop_zip_world: could not read " << e.path << std::endl;
                ok = false;
                break;
            }
            // Only as much as the header promised: a world being written to
            // while this runs must not desync the archive.
            off_t left = e.size;
            while (left > 0) {
                is.read(buf.data(), std::min<off_t>(left, (off_t)buf.size()));
                const std::streamsize got = is.gcount();
                if (got <= 0) {
                    std::cout << "emloop_zip_world: " << e.path
                              << " ended early" << std::endl;
                    ok = false;
                    break;
                }
                if (archive_write_data(a, buf.data(), (size_t)got) < 0) {
                    std::cout << "emloop_zip_world: " << archive_error_string(a)
                              << std::endl;
                    ok = false;
                    break;
                }
                left -= got;
                done += (double)got;
                // Reading a world out of OPFS is slow enough to be worth watching.
                int pct = (totalBytes > 0) ? (int)((100 * done) / totalBytes) : 100;
                if (pct >= reported + 2) {
                    reported = pct;
                    notifyZipProgress(name, pct / 100.0);
                }
            }
            if (!ok)
                break;
        }
    }
    if (archive_write_close(a) != ARCHIVE_OK)
        ok = false;
    archive_write_free(a);
    return ok;
}

static void do_zip_world(const std::string &name) {
    std::vector<TreeEntry> tree;
    if (!persistent || !collectTree(worldPath(name), tree)) {
        std::cout << "emloop_zip_world: no such world: " << name << std::endl;
        notifyWorldZipped(name, nullptr, 0);
        return;
    }
    double totalBytes = 0;
    for (const TreeEntry &e : tree)
        totalBytes += (double)e.size;
    if (totalBytes > (double)ZIP_MAX_BYTES) {
        std::cout << "emloop_zip_world: " << name
                  << " is too big to pack in memory" << std::endl;
        notifyWorldZipped(name, nullptr, 0);
        return;
    }

    std::string out;
    bool ok = false;
    try {
        // A world is mostly map data, which is compressed where it sits, so
        // the archive comes to about what went into it. Asking for that much
        // once beats growing into it a doubling at a time.
        out.reserve((size_t)totalBytes + 64 * 1024);
        ok = writeZip(name, tree, totalBytes, out);
    } catch (const std::exception &err) {
        // Running out of heap is the one that matters here. Better a message
        // than a tab that stops in the middle of packing.
        std::cout << "emloop_zip_world: " << err.what() << std::endl;
        ok = false;
    }
    if (!ok) {
        notifyWorldZipped(name, nullptr, 0);
        return;
    }
    std::cout << "emloop_zip_world: packed " << name << " into " << out.size()
              << " bytes" << std::endl;
    notifyWorldZipped(name, out.data(), out.size());
}

void emloop_zip_world(const char *name) {
    std::string worldName(name ? name : "");
    if (!validWorldName(worldName)) {
        std::cout << "emloop_zip_world: rejecting invalid world name" << std::endl;
        notifyWorldZipped(worldName, nullptr, 0);
        return;
    }
    post([worldName]() { do_zip_world(worldName); });
}

/////////////////////////////////////////////////////////////////////////////
// Installing a world or a game from a zip
/////////////////////////////////////////////////////////////////////////////

// What a game installed from a zip is recorded under in the pack database,
// where a downloaded game carries the version of the pack it came from. No
// pack on the server is ever recorded under this, which is how the launcher
// knows this one is not to be fetched or upgraded. Mirrors
// LOCAL_PACK_VERSION in launcher.js.
#define LOCAL_PACK_VERSION "local"

// How far along an install from a zip is. `phase` is "delete" while what was
// installed under the same name is being cleared out, and "install" while the
// archive is being unpacked.
static void notifyZipInstallProgress(const std::string &kind, const std::string &name,
                                     const char *phase, double fraction) {
    MAIN_THREAD_EM_ASM({
        emloop_zip_install_progress(UTF8ToString($0), UTF8ToString($1),
                                    UTF8ToString($2), $3);
    }, kind.c_str(), name.c_str(), phase, fraction);
}

static void notifyZipInstalled(const std::string &kind, const std::string &name, bool ok) {
    MAIN_THREAD_EM_ASM({
        emloop_zip_installed(UTF8ToString($0), UTF8ToString($1), $2);
    }, kind.c_str(), name.c_str(), ok ? 1 : 0);
}

// Where an install of `kind` under `name` lands.
static std::string installRoot(const std::string &kind, const std::string &name) {
    if (kind == "world")
        return worldPath(name);
    return std::string(GAMES_DIR "/") + name;
}

// The file that says the installed directory is what it claims to be. Luanti
// only lists a world with a world.mt or a game with a game.conf, so an archive
// that leaves neither behind has not installed anything.
static std::string installMarker(const std::string &kind) {
    return (kind == "world") ? "world.mt" : "game.conf";
}

// Delete `root` and everything in it, reporting how far along that is where
// there is enough of it to be worth watching. True if nothing is left.
static bool wipeTree(const std::string &kind, const std::string &name,
                     const std::string &root, bool report) {
    std::vector<TreeEntry> tree;
    if (!collectTree(root, tree))
        return true; // Nothing installed under this name.
    // Children come after their parent, so working backwards reaches each
    // directory only once it has been emptied.
    const size_t total = tree.size();
    size_t done = 0;
    int reported = 0;
    for (size_t i = total; i-- > 0; ) {
        if (tree[i].isDir)
            rmdir(tree[i].path.c_str());
        else
            unlink(tree[i].path.c_str());
        done++;
        // Deleting from OPFS is slow enough to be worth watching.
        int pct = (int)((100 * done) / total);
        if (report && pct >= reported + 2) {
            reported = pct;
            notifyZipInstallProgress(kind, name, "delete", pct / 100.0);
        }
    }
    struct stat st;
    return (lstat(root.c_str(), &st) != 0);
}

// What `path` from the archive installs as, relative to the destination, or an
// empty string if it is not part of what is being installed.
//
// `prefix` is the folder inside the archive that holds the world or game, so
// everything below that is kept and everything else is left out. Anything that
// could reach outside the destination is dropped rather than cleaned up: where
// an archive lands is not the archive's to decide.
static std::string zipEntryRelPath(const std::string &prefix, const std::string &path) {
    std::string p = path;
    // "./" is how some archivers write a path that is already relative.
    while (p.size() >= 2 && p[0] == '.' && p[1] == '/')
        p.erase(0, 2);
    if (p.size() < prefix.size() || p.compare(0, prefix.size(), prefix) != 0)
        return std::string();
    p.erase(0, prefix.size());
    // A directory entry carries a trailing slash, which is not part of a path.
    while (!p.empty() && p.back() == '/')
        p.pop_back();
    for (size_t at = 0; at < p.size(); ) {
        size_t end = p.find('/', at);
        if (end == std::string::npos)
            end = p.size();
        const std::string part = p.substr(at, end - at);
        if (part.empty() || part == "." || part == "..")
            return std::string();
        at = end + 1;
    }
    return p;
}

// Make `path` if it is not there already, and note it in `manifest` the first
// time it is seen, so that uninstalling takes it away again.
static bool noteDir(const std::string &path, std::set<std::string> &seen,
                    std::string &manifest) {
    if (!seen.insert(path).second)
        return true;
    if (mkdir(path.c_str(), 0777) != 0 && errno != EEXIST)
        return false;
    manifest += "D ";
    manifest += path;
    manifest += '\n';
    return true;
}

// Make every directory `rel` sits in, parents first.
static bool noteParents(const std::string &dest, const std::string &rel,
                        std::set<std::string> &seen, std::string &manifest) {
    for (size_t at = rel.find('/'); at != std::string::npos; at = rel.find('/', at + 1)) {
        if (!noteDir(dest + "/" + rel.substr(0, at), seen, manifest))
            return false;
    }
    return true;
}

// Unpack what is below `prefix` in `a` into `dest`, appending every path it
// lays down to `manifest`. `count` is how many entries are expected, which how
// far along this is is measured against.
//
// The count comes from the launcher rather than from a pass over the archive:
// libarchive reads a zip back to front, so how much of the input it has got
// through says nothing about how much is left, and unpacking into OPFS costs
// far more per file than per byte anyway.
static bool extract_zip(struct archive *a, const std::string &kind,
                        const std::string &name, const std::string &prefix,
                        const std::string &dest, size_t count, std::string &manifest)
{
    struct archive *ext = archive_write_disk_new();
    archive_write_disk_set_options(ext, ARCHIVE_EXTRACT_PERM);
    archive_write_disk_set_standard_lookup(ext);
    // Paths are written relative to the working directory, which do_init_fs
    // leaves at "/", the same way a pack is unpacked.
    const std::string relDest = dest.substr(1);
    std::set<std::string> dirs;
    bool ok = true;
    size_t done = 0;
    int reported = 0;
    for (;;) {
        if (count) {
            int pct = (int)std::min<size_t>(100, (100 * done) / count);
            if (pct >= reported + 2) {
                reported = pct;
                notifyZipInstallProgress(kind, name, "install", pct / 100.0);
            }
        }
        struct archive_entry *entry;
        int r = archive_read_next_header(a, &entry);
        if (r == ARCHIVE_EOF)
            break;
        if (r < ARCHIVE_OK)
            std::cout << "emloop_install_zip: read next header: "
                      << archive_error_string(a) << std::endl;
        if (r < ARCHIVE_WARN) {
            ok = false;
            break;
        }
        const char *rawpath = archive_entry_pathname(entry);
        const std::string rel = rawpath ? zipEntryRelPath(prefix, rawpath) : std::string();
        const mode_t type = archive_entry_filetype(entry);
        // Anything outside the folder being installed, and anything that is
        // neither a file nor a directory: a world holds neither, and a link is
        // a way to write somewhere else.
        if (rel.empty() || (type != AE_IFREG && type != AE_IFDIR))
            continue;
        done++;
        const std::string path = dest + "/" + rel;
        // An archive need not carry an entry for a directory before the files
        // in it, so every parent is made on the way rather than when it turns
        // up.
        if (!noteParents(dest, rel, dirs, manifest)) {
            std::cout << "emloop_install_zip: could not create the folders for "
                      << path << std::endl;
            ok = false;
            break;
        }
        if (type == AE_IFDIR) {
            if (!noteDir(path, dirs, manifest)) {
                std::cout << "emloop_install_zip: could not create " << path << std::endl;
                ok = false;
                break;
            }
            continue;
        }
        archive_entry_set_pathname(entry, (relDest + "/" + rel).c_str());
        r = archive_write_header(ext, entry);
        if (r < ARCHIVE_OK)
            std::cout << "emloop_install_zip: write header: "
                      << archive_error_string(ext) << std::endl;
        else if (archive_entry_size(entry) > 0) {
            r = copy_data(a, ext);
            if (r < ARCHIVE_OK)
                std::cout << "emloop_install_zip: copy_data failed" << std::endl;
            if (r < ARCHIVE_WARN) {
                ok = false;
                break;
            }
        }
        if (r >= ARCHIVE_WARN) {
            manifest += "F ";
            manifest += path;
            manifest += '\n';
        }
        r = archive_write_finish_entry(ext);
        if (r < ARCHIVE_OK)
            std::cout << "emloop_install_zip: archive_write_finish_entry: "
                      << archive_error_string(ext) << std::endl;
        if (r < ARCHIVE_WARN) {
            ok = false;
            break;
        }
    }
    archive_write_close(ext);
    archive_write_free(ext);
    return ok;
}

static bool unzip(const std::string &kind, const std::string &name,
                  const std::string &prefix, const std::string &dest,
                  size_t count, void *data, size_t size, std::string &manifest) {
    struct archive *a = archive_read_new();
    bool ok = false;
    if (archive_read_support_format_zip(a) != ARCHIVE_OK) {
        std::cout << "emloop_install_zip failed: zip is not supported" << std::endl;
    } else if (archive_read_open_memory(a, data, size) != ARCHIVE_OK) {
        std::cout << "emloop_install_zip failed: invalid archive" << std::endl;
    } else {
        ok = extract_zip(a, kind, name, prefix, dest, count, manifest);
    }
    archive_read_close(a);
    archive_read_free(a);
    return ok;
}

static void do_install_zip(const std::string &kind, const std::string &name,
                           const std::string &prefix, size_t count,
                           void *data, size_t size) {
    const std::string dest = installRoot(kind, name);
    // A game is recorded in the pack database the way a downloaded one is, so
    // that the page lists it, can add up what it takes, and can uninstall it
    // again. A world is found by looking in worlds/, so there is nothing to
    // record for one. Without persistent storage there is nothing to record
    // into either: the install only lasts as long as the page.
    const bool remember = (kind == "game") && persistent;

    if (remember) {
        // The marker goes first, so that an install cut short leaves the game
        // looking uninstalled rather than installed and half unpacked.
        unlink(packMetaPath(name, ".ver").c_str());
        unlink(packMetaPath(name, ".files").c_str());
    }
    // Whatever was installed under this name is replaced rather than merged
    // with: files the old one had and the new one does not would otherwise
    // stay behind and be loaded alongside it.
    if (!wipeTree(kind, name, dest, true)) {
        std::cout << "emloop_install_zip: could not clear " << dest << std::endl;
        notifyZipInstalled(kind, name, false);
        return;
    }
    notifyZipInstallProgress(kind, name, "install", 0.0);

    std::string manifest;
    std::set<std::string> dirs;
    bool ok = makeDirs(dest) && noteDir(dest, dirs, manifest);
    if (!ok) {
        std::cout << "emloop_install_zip: could not create " << dest << std::endl;
    } else {
        ok = unzip(kind, name, prefix, dest, count, data, size, manifest);
    }
    struct stat st;
    if (ok && stat((dest + "/" + installMarker(kind)).c_str(), &st) != 0) {
        std::cout << "emloop_install_zip: " << dest << " has no "
                  << installMarker(kind) << std::endl;
        ok = false;
    }
    if (!ok) {
        // Half a world is worse than none: Luanti would list it and fail to
        // open it. Take back what was written.
        wipeTree(kind, name, dest, false);
        notifyZipInstalled(kind, name, false);
        return;
    }
    if (remember) {
        if (!makeDirs(PACK_DB_DIR) ||
                !writeWholeFile(packMetaPath(name, ".files"), manifest) ||
                !writeWholeFile(packMetaPath(name, ".ver"), LOCAL_PACK_VERSION)) {
            // The files are all there, but nothing says so. Leaving them
            // would be a game the page cannot see or uninstall.
            std::cout << "emloop_install_zip: could not record " << name
                      << " as installed" << std::endl;
            wipeTree(kind, name, dest, false);
            unlink(packMetaPath(name, ".files").c_str());
            notifyZipInstalled(kind, name, false);
            return;
        }
    }
    std::cout << "emloop_install_zip: installed " << kind << " " << name << std::endl;
    notifyZipInstalled(kind, name, true);
}

void emloop_install_zip(const char *kind, const char *name, const char *prefix,
                        size_t count, void *data, size_t size) {
    std::string zipKind(kind ? kind : "");
    std::string zipName(name ? name : "");
    std::string zipPrefix(prefix ? prefix : "");
    const bool ok = (zipKind == "world") ? validWorldName(zipName)
                  : (zipKind == "game") ? validPackName(zipName)
                  : false;
    if (!ok) {
        std::cout << "emloop_install_zip: rejecting " << zipKind << " "
                  << zipName << std::endl;
        free(data);
        notifyZipInstalled(zipKind, zipName, false);
        return;
    }
    post([zipKind, zipName, zipPrefix, count, data, size]() {
        do_install_zip(zipKind, zipName, zipPrefix, count, data, size);
        free(data);
    });
}

/////////////////////////////////////////////////////////////////////////////
// minetest.conf
/////////////////////////////////////////////////////////////////////////////

static std::string trim(const std::string &s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos)
        return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// The keys already present in a minetest.conf. Values supplied by the launcher
// are applied as defaults rather than overwritten on top, so that settings the
// player changed in-game survive the next launch.
static std::set<std::string> confKeys(const std::string &contents) {
    std::set<std::string> keys;
    std::istringstream is(contents);
    std::string line;
    while (std::getline(is, line)) {
        std::string entry = trim(line);
        if (entry.empty() || entry[0] == '#')
            continue;
        size_t eq = entry.find('=');
        if (eq == std::string::npos)
            continue;
        std::string key = trim(entry.substr(0, eq));
        if (key.empty())
            continue;
        keys.insert(key);
        // Skip the body of a multi-line value.
        if (trim(entry.substr(eq + 1)) == "\"\"\"") {
            while (std::getline(is, line)) {
                if (trim(line) == "\"\"\"")
                    break;
            }
        }
    }
    return keys;
}

// The key/value pairs in a blob from the launcher. Values are single-line,
// which is all the launcher ever sends.
static std::map<std::string, std::string> confEntries(const std::string &contents) {
    std::map<std::string, std::string> entries;
    std::istringstream is(contents);
    std::string line;
    while (std::getline(is, line)) {
        std::string entry = trim(line);
        if (entry.empty() || entry[0] == '#')
            continue;
        size_t eq = entry.find('=');
        if (eq == std::string::npos)
            continue;
        std::string key = trim(entry.substr(0, eq));
        if (key.empty())
            continue;
        entries[key] = trim(entry.substr(eq + 1));
    }
    return entries;
}

// Copies `contents`, giving every key that `forced` has an entry for its new
// value, and taking those keys out of `forced` as it goes. What is left over
// was not in the file at all, and belongs at the end.
static std::string rewriteConf(const std::string &contents,
                               std::map<std::string, std::string> &forced) {
    std::string out;
    std::istringstream is(contents);
    std::string line;
    while (std::getline(is, line)) {
        const std::string entry = trim(line);
        size_t eq = std::string::npos;
        if (!entry.empty() && entry[0] != '#')
            eq = entry.find('=');
        std::string key;
        bool multiline = false;
        if (eq != std::string::npos) {
            key = trim(entry.substr(0, eq));
            multiline = (trim(entry.substr(eq + 1)) == "\"\"\"");
        }
        auto it = key.empty() ? forced.end() : forced.find(key);
        const bool replaced = (it != forced.end());
        if (replaced) {
            out += key + " = " + it->second + "\n";
            forced.erase(it);
        } else {
            out += line;
            out.push_back('\n');
        }
        if (multiline) {
            // The rest of the old value runs to the closing marker, and only
            // belongs in the output if the key was left alone.
            while (std::getline(is, line)) {
                if (!replaced) {
                    out += line;
                    out.push_back('\n');
                }
                if (trim(line) == "\"\"\"")
                    break;
            }
        }
    }
    return out;
}

static void do_set_conf(const std::string &defaults, const std::string &overrides) {
    const std::string path = LUANTI_ROOT "/minetest.conf";

    std::string existing;
    readWholeFile(path, existing);

    std::map<std::string, std::string> forced = confEntries(overrides);
    std::string out = rewriteConf(existing, forced);
    if (!out.empty() && out.back() != '\n')
        out.push_back('\n');
    // Whatever the file did not already have.
    for (const auto &entry : forced)
        out += entry.first + " = " + entry.second + "\n";

    std::set<std::string> present = confKeys(out);
    std::istringstream is(defaults);
    std::string line;
    while (std::getline(is, line)) {
        std::string entry = trim(line);
        if (entry.empty() || entry[0] == '#')
            continue;
        size_t eq = entry.find('=');
        if (eq == std::string::npos)
            continue;
        std::string key = trim(entry.substr(0, eq));
        if (key.empty() || present.count(key))
            continue;
        present.insert(key);
        out += entry;
        out.push_back('\n');
    }

    if (out == existing)
        return;
    if (!writeWholeFile(path, out))
        std::cout << "emloop_set_conf: could not write " << path << std::endl;
}

void emloop_set_conf(const char *defaults, const char *overrides) {
    std::string defaultConf(defaults ? defaults : "");
    std::string overrideConf(overrides ? overrides : "");
    post([defaultConf, overrideConf]() { do_set_conf(defaultConf, overrideConf); });
}

/////////////////////////////////////////////////////////////////////////////
// Terminal
/////////////////////////////////////////////////////////////////////////////
//
// A server-only run (--server) never opens a window: SDL is not initialized,
// nothing is ever drawn, and the canvas would sit there black. The page shows a
// terminal instead, and it is this process's stdin, stdout and stderr.
//
// In:  what is typed arrives through emloop_terminal_input() as the bytes a tty
//      would deliver -- escape sequences and all, neither echoed nor
//      line-edited on the way -- and goes into a pipe that is fd 0. Reading
//      standard input is all it takes to find out what was typed.
// Out: fd 1 and fd 2 are a pipe as well, emptied into the terminal by a thread
//      of its own. Printing is all it takes to put something on the screen, and
//      every byte survives whatever wrote it.
//
// WasmFS's own stdout cannot do that job. It buffers fd 1 until it sees a
// newline, hands the line to emscripten_out(), and drops the delimiter on the
// way -- see WritingStdFile in wasmfs. That suits a log and nothing else. Of a
// 14-byte screen update ("A\x1b[31m\nB\0C\x1b[0m") it eats two bytes outright,
// leaves the five after the last delimiter sitting in the buffer until
// something unrelated prints, and delivers the rest as two fragments with no
// way to tell where the lines really ended. A pipe keeps all fourteen, in
// order. What that is worth is that a program which draws a screen rather than
// printing lines -- ncurses, when it arrives -- needs no special channel: it
// writes to STDOUT_FILENO like anything else.

namespace {

std::mutex terminal_mutex;

// How big the terminal is, in character cells, as of the last resize. What a
// SIGWINCH would otherwise announce.
int terminal_cols = 80;
int terminal_rows = 24;

// The write end of the pipe behind fd 0. -1 until the terminal is attached.
std::atomic<int> terminal_stdin_fd{-1};

// Bumped whenever something is typed, so that a thread with nothing to read has
// something to wait on. A WasmFS pipe cannot be waited on: read() answers 0
// rather than blocking, and while poll() does report the pipe readable once it
// holds anything, it returns at once however long a timeout it is given. So
// this is what stands in for the wait a tty would have provided.
std::mutex terminal_input_mutex;
std::condition_variable terminal_input_cond;
uint64_t terminal_input_seq = 0;

// How often the pipe behind fd 1 is emptied. Nothing can be waited on here: a
// WasmFS pipe never blocks a reader, and the writers are whatever printed, so
// there is no equivalent of the counter above to be woken by. Output is picked
// up by asking for it.
constexpr int TERMINAL_POLL_MS = 5;

// Put `len` bytes on the screen as they are. Length-counted rather than
// NUL-terminated: a screen update is arbitrary bytes, and terminfo padding is
// made of NULs, so a C string would stop at the first one.
//
// Never call this holding one of the locks above. It waits for the browser
// thread, and the browser thread is what takes those to deliver a keystroke or
// a resize.
void terminalSend(const char *data, size_t len) {
    MAIN_THREAD_EM_ASM({
        emloop_terminal_output($0, $1);
    }, data, (int)len);
}

// The next byte of standard input. `ms` is how long to wait for one; negative
// waits as long as it takes. -1 if nothing arrives in time.
int terminalGetChar(int ms) {
    for (;;) {
        // Read before the wait, and note where the counter stood before the
        // read, so that input landing between the two is not slept through.
        uint64_t seen;
        {
            std::lock_guard<std::mutex> lock(terminal_input_mutex);
            seen = terminal_input_seq;
        }
        unsigned char c;
        if (read(STDIN_FILENO, &c, 1) == 1)
            return c;

        std::unique_lock<std::mutex> lock(terminal_input_mutex);
        auto typed = [&]() { return terminal_input_seq != seen; };
        if (ms < 0) {
            terminal_input_cond.wait(lock, typed);
        } else if (!terminal_input_cond.wait_for(
                       lock, std::chrono::milliseconds(ms), typed)) {
            return -1;
        }
    }
}

// The next byte of standard input, waiting as long as it takes.
int terminalGetChar() {
    return terminalGetChar(-1);
}

} // namespace

void emloop_terminal_input(const char *data, int len) {
    const int fd = terminal_stdin_fd;
    if (fd < 0 || !data || len <= 0)
        return;
    // Called on the browser thread, and written from there. A pipe is plain
    // memory with no backend behind it, so unlike the filesystem work above
    // this needs no detour through main's worker thread.
    if (write(fd, data, (size_t)len) < 0)
        return;
    {
        std::lock_guard<std::mutex> lock(terminal_input_mutex);
        terminal_input_seq++;
    }
    terminal_input_cond.notify_all();
}

void emloop_terminal_resize(int cols, int rows) {
    std::lock_guard<std::mutex> lock(terminal_mutex);
    terminal_cols = cols;
    terminal_rows = rows;
}

namespace {

// Empty the pipe behind fd 1 into the terminal, for as long as the run lasts.
void terminalForwardLoop(int fd) {
    // The browser console is where a run is read back from after the fact, and
    // it can only show whole lines, so it gets them reassembled here. The
    // terminal itself gets the bytes as they come.
    std::string line;
    char buf[4096];
    for (;;) {
        ssize_t got = read(fd, buf, sizeof(buf));
        if (got <= 0) {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(TERMINAL_POLL_MS));
            continue;
        }
        terminalSend(buf, (size_t)got);
        for (ssize_t i = 0; i < got; i++) {
            if (buf[i] != '\n') {
                line.push_back(buf[i]);
                continue;
            }
            EM_ASM({ console.log(UTF8ToString($0)); }, line.c_str());
            line.clear();
        }
    }
}

} // namespace

// Give this process the terminal's standard input, output and error. Called
// once, before anything that prints or reads.
static void terminalAttachStdio() {
    int out_fds[2];
    if (pipe(out_fds) != 0) {
        std::cout << "terminal: pipe() failed, output stays on the page console"
                  << std::endl;
        return;
    }
    if (dup2(out_fds[1], STDOUT_FILENO) < 0 ||
        dup2(out_fds[1], STDERR_FILENO) < 0) {
        std::cout << "terminal: dup2() failed, output stays on the page console"
                  << std::endl;
        return;
    }
    // libc can no longer tell that fd 1 is a terminal, and musl buffers what is
    // not a terminal in full blocks. A log that appears a block at a time is no
    // use to anyone watching a server start, so ask for the buffering a tty
    // would have got. A program that draws a screen does its own flushing and
    // is not affected either way.
    setvbuf(stdout, nullptr, _IOLBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);

    std::thread(terminalForwardLoop, out_fds[0]).detach();

    // Standard output is the terminal from here on, so anything below is said
    // where it will be read.
    int in_fds[2];
    if (pipe(in_fds) != 0) {
        std::cout << "terminal: pipe() failed, nothing typed will be readable"
                  << std::endl;
        return;
    }
    if (dup2(in_fds[0], STDIN_FILENO) < 0) {
        std::cout << "terminal: dup2() failed, nothing typed will be readable"
                  << std::endl;
        return;
    }
    // Only now, so that nothing is written to the pipe before fd 0 is it.
    terminal_stdin_fd = in_fds[1];
}

// Print without waiting for the line to end, the way a program that owns a
// terminal does. Nothing special is needed: stdout is the pipe, so this is an
// ordinary write and a flush.
static void termPrint(const std::string &text) {
    fwrite(text.data(), 1, text.size(), stdout);
    fflush(stdout);
}

// TEMPORARY. Luanti ignores --terminal for now: the wasm build has no ncurses,
// so run_dedicated_server() prints that it is ignoring the flag and runs the
// plain server loop, and nothing in the module is on the other end of the byte
// stream above. This stands in for that program until ncurses arrives, reading
// a line at a time and handing it straight back, which is enough to see that
// keystrokes reach the module and that what it prints reaches the screen --
// over the same fd, with the same flushing, that ncurses will use. Delete it,
// and the call in main(), once something real owns the terminal.
static int terminalEchoLoop() {
    termPrint("Luanti terminal echo test.\n"
                  "Nothing in the module reads the terminal yet, so this "
                  "stands in for it: what you type comes back.\n");

    std::string line;
    for (;;) {
        int cols, rows;
        {
            std::lock_guard<std::mutex> lock(terminal_mutex);
            cols = terminal_cols;
            rows = terminal_rows;
        }
        termPrint("\n[" + std::to_string(cols) + "x" +
                      std::to_string(rows) + "] $ ");

        line.clear();
        for (;;) {
            int c = terminalGetChar();
            if (c == '\r' || c == '\n') {
                termPrint("\n");
                break;
            }
            if (c == 0x03) { // Ctrl+C
                termPrint("^C\n");
                line.clear();
                break;
            }
            if (c == 0x08 || c == 0x7f) { // Backspace
                if (!line.empty()) {
                    line.pop_back();
                    termPrint("\b \b");
                }
                continue;
            }
            if (c == 0x1b) {
                // An arrow or function key. Swallow the whole sequence rather
                // than echoing its letters as if they had been typed. A lone
                // ESC is followed by nothing, hence the wait rather than a
                // plain read.
                int next = terminalGetChar(25);
                if (next == '[' || next == 'O') {
                    int final_byte;
                    do {
                        final_byte = terminalGetChar(25);
                    } while (final_byte >= 0x30 && final_byte <= 0x3f);
                }
                continue;
            }
            if (c < 0x20) {
                continue; // Some other control byte, with nothing to do here
            }
            line.push_back((char)c);
            termPrint(std::string(1, (char)c));
        }

        if (!line.empty()) {
            // Once unflushed through iostreams as well, to show that an
            // ordinary log line and the prompt above share one screen and one
            // order.
            termPrint("You typed: " + line + "\n");
            std::cout << "and logged it: " << line << std::endl;
        }
    }
}

// Whether this run asked for a terminal. Luanti's own --terminal handling is
// compiled out without ncurses, so for now this is only read here.
static bool terminalWanted(int argc, char *argv[]) {
    for (int i = 0; i < argc; i++) {
        if (argv[i] && std::string(argv[i]) == "--terminal")
            return true;
    }
    return false;
}

/////////////////////////////////////////////////////////////////////////////
// Startup
/////////////////////////////////////////////////////////////////////////////

int main2(int argc, char *argv[]);

// This is called in the browser thread. main is called in a worker
void emloop_invoke_main(int argc, char* argv[]) {
    emscripten_set_pointerlockchange_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, 0, 1, report_pointerlockchange);
    emscripten_set_pointerlockchange_callback("#canvas", 0, 1, report_pointerlockchange);
    emscripten_set_pointerlockerror_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, 0, 1, report_pointerlockerror);
    emscripten_set_pointerlockerror_callback("#canvas", 0, 1, report_pointerlockerror);

    emscripten_set_keydown_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, true, on_key);
    emscripten_set_mousedown_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, true, on_mouse);

    post([argc, argv]() {
        main_argc = argc;
        main_argv = argv;
        main_requested = true;
    });
}

// Called from the browser thread.
void emloop_request_exit() {
    // Does the same thing as SIGINT/SIGTERM.
    *porting::signal_handler_killstatus() = true;
}

// Run queued filesystem work until the launcher asks for main().
static void emloop_main_loop() {
    while (!main_requested) {
        std::function<void()> work;
        {
            std::unique_lock<std::mutex> lock(queue_mutex);
            queue_cond.wait(lock, []() { return !queue.empty(); });
            work = std::move(queue.front());
            queue.pop_front();
        }
        work();
    }
}

int main(int argc, char *argv[])
{
    std::cout << "ENTERED main()" << std::endl;

    emloop_init();

    MAIN_THREAD_EM_ASM({
        emloop_ready();
    });

    emloop_main_loop();

    std::cout << "Main received args:" << std::endl;
    for (int i = 0; i < main_argc; i++) {
        std::cout << "    " << main_argv[i] << std::endl;
    }
    // Everything printed from here on belongs to the terminal, if there is one.
    const bool wants_terminal = terminalWanted(main_argc, main_argv);
    if (wants_terminal)
        terminalAttachStdio();

    int retval = main2(main_argc, main_argv);

    // The player quit. Nothing draws to the canvas after this, so tell the
    // launcher rather than leaving the last frame frozen on the screen.
    std::cout << "main() returning " << retval << std::endl;
    MAIN_THREAD_EM_ASM({
        emloop_exited($0);
    }, retval);
    return retval;
}

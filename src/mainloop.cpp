#include "mainloop.h"
#include "volume_backend.h"
#include "porting.h" // signal_handler_killstatus
#include <emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/wasmfs.h>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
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

#include <algorithm>
#include <cstring>

#include <dirent.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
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

    // Unpack a pack into the luanti root folder.
    // Replaces files that already exist at the same path.
    // Takes ownership of `data`, which must come from malloc().
    // Answers asynchronously with emloop_pack_installed().
    EMSCRIPTEN_KEEPALIVE
    void emloop_install_pack(const char *name, void *data, size_t size);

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

    // List the directories in the worlds folder. Answers asynchronously with
    // emloop_worlds_listed(), passing their names one per line.
    // Must not be called before emloop_fs_ready().
    EMSCRIPTEN_KEEPALIVE
    void emloop_list_worlds();

    // Zip up the world directory `name` (one of the names listed above).
    // The zip is handed to the page as it is made, in pieces, through
    // emloop_world_zip_chunk(), then emloop_world_zip_done() ends it. Both
    // carry `id`, which is the caller's own.
    // Must not be called before emloop_fs_ready().
    EMSCRIPTEN_KEEPALIVE
    void emloop_zip_world(int id, const char *name);

    // Measure what the games and worlds take, and /luanti as a whole.
    // Answers asynchronously with emloop_disk_usage_done(), passing `id` and
    // a JSON object:
    //   games, worlds  [[name, bytes], ...], each a folder and all below it
    //   total          bytes of every file below /luanti
    //   volume         bytes the volume's files take in OPFS (volume mode),
    //                  or -1
    // Sizes are of the files' contents. Must not be called before
    // emloop_fs_ready().
    EMSCRIPTEN_KEEPALIVE
    void emloop_disk_usage(int id);

    // Uploading a world from a .zip, in two steps.
    //
    // First the zip is checked: it must hold one world folder (with a
    // world.mt in it) and nothing else, apart from a __MACOSX folder, which
    // is passed over. Takes ownership of `data`, which must
    // come from malloc(). Answers asynchronously with
    // emloop_upload_world_checked(id, name, exists, error): the world's name
    // and whether a world of that name is there already, or why the zip will
    // not do. A zip that passed is kept, under `id`, for the second step.
    //
    // Then emloop_upload_world_install() unpacks it into the worlds folder,
    // replacing the world already there only if `replace` is set, and answers
    // with emloop_upload_world_done(id, error), error being null on success.
    // emloop_upload_world_discard() lets go of a checked zip instead.
    //
    // Must not be called before emloop_fs_ready().
    EMSCRIPTEN_KEEPALIVE
    void emloop_upload_world_check(int id, void *data, size_t size);
    EMSCRIPTEN_KEEPALIVE
    void emloop_upload_world_install(int id, int replace);
    EMSCRIPTEN_KEEPALIVE
    void emloop_upload_world_discard(int id);

    // Screenshots, in the screenshots folder.
    //
    // emloop_list_screenshots() answers with emloop_screenshots_listed(),
    // passing the file names one per line.
    //
    // emloop_read_screenshot() answers with emloop_screenshot_read(id, ptr,
    // len, error): the file's bytes, there only for the length of the call,
    // or why they could not be had. `id` is the caller's own.
    //
    // emloop_delete_screenshot() answers with emloop_screenshot_deleted(id,
    // error), error being null on success.
    //
    // Must not be called before emloop_fs_ready().
    EMSCRIPTEN_KEEPALIVE
    void emloop_list_screenshots();
    EMSCRIPTEN_KEEPALIVE
    void emloop_read_screenshot(int id, const char *name);
    EMSCRIPTEN_KEEPALIVE
    void emloop_delete_screenshot(int id, const char *name);
}

namespace emloop_private {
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
    const bool persistent = (mode != 0);
    std::cout << "emloop_init_fs: " LUANTI_ROOT " is backed by " << kind << std::endl;
    MAIN_THREAD_EM_ASM({
        emloop_fs_ready($0);
    }, persistent ? 1 : 0);
}

void emloop_init_fs(int mode) {
    post([mode]() { do_init_fs(mode); });
}

/////////////////////////////////////////////////////////////////////////////
// Pack installation
/////////////////////////////////////////////////////////////////////////////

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
static bool extract_archive(struct archive *a, const std::string &name, size_t total)
{
    struct archive *ext = archive_write_disk_new();
    archive_write_disk_set_options(ext, ARCHIVE_EXTRACT_PERM);
    archive_write_disk_set_standard_lookup(ext);
    // Unpacking into OPFS takes a few seconds, so keep the launcher's progress
    // bar moving. How much of the compressed input has been consumed is a good
    // enough stand-in for how much work is left.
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

static bool unpack(const std::string &name, void *data, size_t size) {
    struct archive *a = archive_read_new();
    bool ok = false;
    if (archive_read_support_filter_zstd(a) != ARCHIVE_OK) {
        std::cout << "emloop_install_pack failed: zstd not supported" << std::endl;
    } else if (archive_read_support_format_tar(a) != ARCHIVE_OK) {
        std::cout << "emloop_install_pack failed: tar not supported" << std::endl;
    } else if (archive_read_open_memory(a, data, size) != ARCHIVE_OK) {
        std::cout << "emloop_install_pack failed: invalid archive" << std::endl;
    } else if (extract_archive(a, name, size)) {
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

void emloop_install_pack(const char *name, void *data, size_t size) {
    std::string packName(name ? name : "");
    post([packName, data, size]() {
        unpack(packName, data, size);
        free(data);
        notifyPackInstalled(packName);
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
// order.

namespace {

// The write end of the pipe behind fd 0. -1 until the terminal is attached.
std::atomic<int> terminal_stdin_fd{-1};

// How often the pipe behind fd 1 is emptied. Nothing can be waited on here: a
// WasmFS pipe never blocks a reader, so output is picked up by asking for it.
constexpr int TERMINAL_POLL_MS = 5;

// Put `len` bytes on the screen as they are. Length-counted rather than
// NUL-terminated: a screen update is arbitrary bytes, and terminfo padding is
// made of NULs, so a C string would stop at the first one.
void terminalSend(const char *data, size_t len) {
    MAIN_THREAD_EM_ASM({
        emloop_terminal_output($0, $1);
    }, data, (int)len);
}

} // namespace

void emloop_terminal_input(const char *data, int len) {
    const int fd = terminal_stdin_fd;
    if (fd < 0 || !data || len <= 0)
        return;
    // Called on the browser thread, and written from there. A pipe is plain
    // memory with no backend behind it, so unlike the filesystem work above
    // this needs no detour through main's worker thread.
    (void)write(fd, data, (size_t)len);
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
// Worlds: listing, downloading and uploading. Screenshots. Disk usage.
/////////////////////////////////////////////////////////////////////////////
//
// These are asked for from the settings menu at any time once storage is up,
// including while the game is running. By then main's worker thread belongs to
// the game and no longer runs the queue above, so the work is done on a thread
// of its own instead. Every storage backend can be used from any thread.

#define LUANTI_WORLDS LUANTI_ROOT "/worlds"
#define LUANTI_GAMES LUANTI_ROOT "/games"
// Where screenshot_path (by default "screenshots") puts them.
#define LUANTI_SCREENSHOTS LUANTI_ROOT "/screenshots"

namespace {

std::mutex service_mutex;
std::condition_variable service_cond;
std::deque<std::function<void()>> service_queue;
bool service_started = false;

void serviceLoop() {
    for (;;) {
        std::function<void()> work;
        {
            std::unique_lock<std::mutex> lock(service_mutex);
            service_cond.wait(lock, []() { return !service_queue.empty(); });
            work = std::move(service_queue.front());
            service_queue.pop_front();
        }
        work();
    }
}

// Runs `work` on the service thread, one job at a time, in order.
void servicePost(std::function<void()> work) {
    {
        std::lock_guard<std::mutex> lock(service_mutex);
        service_queue.push_back(std::move(work));
        if (!service_started) {
            service_started = true;
            std::thread(serviceLoop).detach();
        }
    }
    service_cond.notify_one();
}

// The names in `dir`, sorted, without "." and "..".
std::vector<std::string> listDir(const std::string &dir) {
    std::vector<std::string> names;
    DIR *d = opendir(dir.c_str());
    if (!d)
        return names;
    while (struct dirent *ent = readdir(d)) {
        std::string name = ent->d_name;
        if (name == "." || name == "..")
            continue;
        names.push_back(name);
    }
    closedir(d);
    std::sort(names.begin(), names.end());
    return names;
}

bool isDirectory(const std::string &path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// A world name the page sent back: a single path component, nothing that
// would reach outside the worlds folder.
bool validWorldName(const std::string &name) {
    return !name.empty() && name != "." && name != ".." &&
            name.find('/') == std::string::npos &&
            name.find('\n') == std::string::npos;
}

void do_list_worlds() {
    std::string joined;
    for (const std::string &name : listDir(LUANTI_WORLDS)) {
        // A name with a newline in it could not be told apart from two names,
        // and Luanti never makes one.
        if (!validWorldName(name) || !isDirectory(LUANTI_WORLDS "/" + name))
            continue;
        joined += name;
        joined.push_back('\n');
    }
    MAIN_THREAD_EM_ASM({
        emloop_worlds_listed(UTF8ToString($0));
    }, joined.c_str());
}

// How much of the zip is collected before it is handed to the page. The
// page keeps the pieces until the end, so the whole zip is never held in the
// module's own memory.
constexpr size_t ZIP_CHUNK = 1 << 20;

struct ZipSink {
    int id;
    std::vector<char> buf;

    void flush() {
        if (buf.empty())
            return;
        // Synchronous: the page copies the bytes out before this returns.
        MAIN_THREAD_EM_ASM({
            emloop_world_zip_chunk($0, $1, $2);
        }, id, buf.data(), (int)buf.size());
        buf.clear();
    }
};

la_ssize_t zipWrite(struct archive *, void *client, const void *data, size_t n) {
    ZipSink *sink = static_cast<ZipSink *>(client);
    const char *bytes = static_cast<const char *>(data);
    sink->buf.insert(sink->buf.end(), bytes, bytes + n);
    if (sink->buf.size() >= ZIP_CHUNK)
        sink->flush();
    return (la_ssize_t)n;
}

// Adds `path` on disk to the zip as `arcPath`, and everything below it if it
// is a directory. Anything that is neither a file nor a directory is left out.
bool zipAdd(struct archive *a, const std::string &path, const std::string &arcPath,
        std::string &error) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
        error = "could not stat " + path + ": " + strerror(errno);
        return false;
    }
    const bool dir = S_ISDIR(st.st_mode);
    if (!dir && !S_ISREG(st.st_mode))
        return true;

    struct archive_entry *entry = archive_entry_new();
    archive_entry_update_pathname_utf8(entry, arcPath.c_str());
    archive_entry_set_filetype(entry, dir ? AE_IFDIR : AE_IFREG);
    archive_entry_set_perm(entry, dir ? 0755 : 0644);
    archive_entry_set_mtime(entry, st.st_mtime, 0);
    if (!dir)
        archive_entry_set_size(entry, st.st_size);
    int r = archive_write_header(a, entry);
    archive_entry_free(entry);
    if (r < ARCHIVE_OK) {
        error = "could not add " + arcPath + ": " + archive_error_string(a);
        return false;
    }

    if (dir) {
        for (const std::string &name : listDir(path)) {
            if (!zipAdd(a, path + "/" + name, arcPath + "/" + name, error))
                return false;
        }
        return true;
    }

    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        error = "could not open " + path + ": " + strerror(errno);
        return false;
    }
    // A world in play may be written to while it is read. Whatever is there
    // is taken as it is: if the file has shrunk, the zip records the size it
    // actually got, and if it has grown, the rest is left out.
    std::vector<char> buf(64 * 1024);
    bool ok = true;
    for (;;) {
        ssize_t got = read(fd, buf.data(), buf.size());
        if (got == 0)
            break;
        if (got < 0) {
            error = "could not read " + path + ": " + strerror(errno);
            ok = false;
            break;
        }
        if (archive_write_data(a, buf.data(), (size_t)got) < 0) {
            error = "could not add " + arcPath + ": " + archive_error_string(a);
            ok = false;
            break;
        }
    }
    close(fd);
    return ok;
}

void do_zip_world(int id, const std::string &name) {
    std::string error;
    ZipSink sink{id, {}};
    const std::string path = LUANTI_WORLDS "/" + name;
    if (!validWorldName(name) || !isDirectory(path)) {
        error = "no world named " + name;
    } else {
        struct archive *a = archive_write_new();
        archive_write_set_format_zip(a);
        // Without this the end of the zip is padded out to a whole block.
        archive_write_set_bytes_in_last_block(a, 1);
        if (archive_write_open(a, &sink, nullptr, zipWrite, nullptr) != ARCHIVE_OK) {
            error = std::string("could not start the zip: ") + archive_error_string(a);
        } else {
            // The world's own folder is the top of the zip, so that unzipping
            // it into a worlds folder puts it in place.
            zipAdd(a, path, name, error);
            // Writes the central directory, which a zip cannot do without.
            if (archive_write_close(a) != ARCHIVE_OK && error.empty())
                error = std::string("could not finish the zip: ") + archive_error_string(a);
        }
        archive_write_free(a);
    }
    if (error.empty())
        sink.flush();
    else
        std::cout << "emloop_zip_world: " << error << std::endl;
    MAIN_THREAD_EM_ASM({
        emloop_world_zip_done($0, $1 ? UTF8ToString($1) : null);
    }, id, error.empty() ? nullptr : error.c_str());
}

// The bytes of every regular file at or below `path`. Symlinks are not
// followed, so nothing is counted twice and no loop is walked forever.
int64_t treeBytes(const std::string &path) {
    struct stat st;
    if (lstat(path.c_str(), &st) != 0)
        return 0;
    if (S_ISREG(st.st_mode))
        return st.st_size;
    if (!S_ISDIR(st.st_mode))
        return 0;
    int64_t total = 0;
    for (const std::string &name : listDir(path))
        total += treeBytes(path + "/" + name);
    return total;
}

std::string jsonString(const std::string &s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (c < 0x20) {
            char buf[8];
            snprintf(buf, sizeof buf, "\\u%04x", c);
            out += buf;
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
    return out;
}

// [[name, bytes], ...] for each folder in `dir`.
std::string folderSizesJson(const std::string &dir) {
    std::string out = "[";
    for (const std::string &name : listDir(dir)) {
        const std::string path = dir + "/" + name;
        if (!isDirectory(path))
            continue;
        if (out.size() > 1)
            out.push_back(',');
        out += "[" + jsonString(name) + "," + std::to_string(treeBytes(path)) + "]";
    }
    out.push_back(']');
    return out;
}

void do_disk_usage(int id) {
    const double volume = volume_file_bytes();
    const std::string json = "{\"games\":" + folderSizesJson(LUANTI_GAMES) +
            ",\"worlds\":" + folderSizesJson(LUANTI_WORLDS) +
            ",\"total\":" + std::to_string(treeBytes(LUANTI_ROOT)) +
            ",\"volume\":" + std::to_string((int64_t)volume) + "}";
    MAIN_THREAD_EM_ASM({
        emloop_disk_usage_done($0, UTF8ToString($1));
    }, id, json.c_str());
}

// Deletes `path`, and everything below it if it is a folder.
bool removeTree(const std::string &path, std::string &error) {
    struct stat st;
    if (lstat(path.c_str(), &st) != 0) {
        if (errno == ENOENT)
            return true;
        error = "could not stat " + path + ": " + strerror(errno);
        return false;
    }
    if (S_ISDIR(st.st_mode)) {
        for (const std::string &name : listDir(path)) {
            if (!removeTree(path + "/" + name, error))
                return false;
        }
        if (rmdir(path.c_str()) != 0) {
            error = "could not remove " + path + ": " + strerror(errno);
            return false;
        }
    } else if (unlink(path.c_str()) != 0) {
        error = "could not remove " + path + ": " + strerror(errno);
        return false;
    }
    return true;
}

// Zips that have been checked and wait to be installed or discarded, by the
// page's id. Only touched on the service thread.
struct WorldUpload {
    void *data;
    size_t size;
    std::string name;
};
std::map<int, WorldUpload> worldUploads;

// Opens a zip held in memory for reading, or returns null with `error` set.
struct archive *openZip(void *data, size_t size, std::string &error) {
    struct archive *a = archive_read_new();
    archive_read_support_format_zip(a);
    if (archive_read_open_memory(a, data, size) != ARCHIVE_OK) {
        error = std::string("not a .zip file (") + archive_error_string(a) + ")";
        archive_read_free(a);
        return nullptr;
    }
    return a;
}

const char *entryPath(struct archive_entry *entry) {
    const char *p = archive_entry_pathname_utf8(entry);
    return p ? p : archive_entry_pathname(entry);
}

// What macOS adds to a zip it makes (resource forks and the like), in a
// folder of its own beside the world. Not part of the world, so passed over.
bool isMacMetadata(const char *path) {
    return path && strncmp(path, "__MACOSX", 8) == 0 &&
            (path[8] == '\0' || path[8] == '/');
}

// Checks that the zip holds one world folder and nothing else, every path in
// it inside that folder. Sets `name` to the folder's name, or `error` to why
// the zip will not do.
bool checkWorldZip(void *data, size_t size, std::string &name, std::string &error) {
    struct archive *a = openZip(data, size, error);
    if (!a)
        return false;
    bool hasWorldMt = false;
    for (;;) {
        struct archive_entry *entry;
        int r = archive_read_next_header(a, &entry);
        if (r == ARCHIVE_EOF)
            break;
        if (r < ARCHIVE_WARN) {
            error = std::string("the .zip file is damaged (") + archive_error_string(a) + ")";
            break;
        }
        const char *p = entryPath(entry);
        if (isMacMetadata(p))
            continue;
        std::string path = p ? p : "";
        if (path.empty() || path[0] == '/' || path.find('\\') != std::string::npos) {
            error = "the .zip file has an unusable path in it: " + path;
            break;
        }
        // The parts of the path. A folder's path may end in a slash.
        std::vector<std::string> parts;
        size_t start = 0;
        for (;;) {
            size_t slash = path.find('/', start);
            parts.push_back(path.substr(start, slash == std::string::npos ? slash : slash - start));
            if (slash == std::string::npos)
                break;
            start = slash + 1;
        }
        if (parts.size() > 1 && parts.back().empty())
            parts.pop_back();
        bool bad = false;
        for (const std::string &part : parts)
            bad = bad || part.empty() || part == "." || part == "..";
        if (bad || !validWorldName(parts[0])) {
            error = "the .zip file has an unusable path in it: " + path;
            break;
        }
        if (name.empty()) {
            name = parts[0];
        } else if (parts[0] != name) {
            error = "the .zip file holds more than one folder (" + name +
                    " and " + parts[0] + "); it must hold just one world";
            break;
        }
        const mode_t type = archive_entry_filetype(entry);
        if (type != AE_IFDIR && type != AE_IFREG) {
            error = "the .zip file holds something that is not a file or folder: " + path;
            break;
        }
        if (parts.size() == 1 && type != AE_IFDIR) {
            error = "the .zip file holds a file outside of a world folder: " + path;
            break;
        }
        if (parts.size() == 2 && parts[1] == "world.mt" && type == AE_IFREG)
            hasWorldMt = true;
    }
    archive_read_free(a);
    if (error.empty() && name.empty())
        error = "the .zip file is empty";
    if (error.empty() && !hasWorldMt)
        error = "the folder " + name + " has no world.mt in it, so it is not a Luanti world";
    return error.empty();
}

// Unpacks a zip that passed checkWorldZip() into the worlds folder.
bool extractWorldZip(void *data, size_t size, std::string &error) {
    struct archive *a = openZip(data, size, error);
    if (!a)
        return false;
    struct archive *ext = archive_write_disk_new();
    // Not ARCHIVE_EXTRACT_SECURE_SYMLINKS: its check walks the path with
    // openat() from an opendir() of ".", which WasmFS cannot do, so every
    // entry would fail with "Could not open". checkWorldZip() has already
    // refused any zip with a link in it, or a path reaching outside its
    // world folder.
    archive_write_disk_set_options(ext, ARCHIVE_EXTRACT_SECURE_NODOTDOT);
    for (;;) {
        struct archive_entry *entry;
        int r = archive_read_next_header(a, &entry);
        if (r == ARCHIVE_EOF)
            break;
        if (r < ARCHIVE_WARN) {
            error = std::string("could not read the .zip file: ") + archive_error_string(a);
            break;
        }
        const char *p = entryPath(entry);
        if (isMacMetadata(p))
            continue;
        const std::string path = LUANTI_WORLDS "/" + std::string(p ? p : "");
        const bool dir = (archive_entry_filetype(entry) == AE_IFDIR);
        archive_entry_update_pathname_utf8(entry, path.c_str());
        // Whatever the zip says, so that a zip made elsewhere cannot leave a
        // file the game is unable to read.
        archive_entry_set_perm(entry, dir ? 0755 : 0644);
        if (archive_write_header(ext, entry) < ARCHIVE_WARN) {
            error = "could not create " + path + ": " + archive_error_string(ext);
            break;
        }
        if (!dir && archive_entry_size(entry) != 0 && copy_data(a, ext) < ARCHIVE_WARN) {
            const char *why = archive_error_string(ext);
            if (!why)
                why = archive_error_string(a);
            error = "could not unpack " + path + ": " + (why ? why : "unknown error");
            break;
        }
        if (archive_write_finish_entry(ext) < ARCHIVE_WARN) {
            error = "could not finish " + path + ": " + archive_error_string(ext);
            break;
        }
    }
    archive_write_close(ext);
    archive_write_free(ext);
    archive_read_free(a);
    return error.empty();
}

void do_upload_world_check(int id, void *data, size_t size) {
    std::string name, error;
    bool exists = false;
    if (checkWorldZip(data, size, name, error)) {
        struct stat st;
        exists = (lstat((LUANTI_WORLDS "/" + name).c_str(), &st) == 0);
        worldUploads[id] = WorldUpload{data, size, name};
    } else {
        free(data);
        std::cout << "emloop_upload_world: " << error << std::endl;
    }
    MAIN_THREAD_EM_ASM({
        emloop_upload_world_checked($0, $1 ? UTF8ToString($1) : null, $2,
                                    $3 ? UTF8ToString($3) : null);
    }, id, error.empty() ? name.c_str() : nullptr, exists ? 1 : 0,
       error.empty() ? nullptr : error.c_str());
}

void do_upload_world_install(int id, bool replace) {
    std::string error;
    auto it = worldUploads.find(id);
    if (it == worldUploads.end()) {
        error = "the upload is no longer there";
    } else {
        const WorldUpload upload = it->second;
        worldUploads.erase(it);
        const std::string path = LUANTI_WORLDS "/" + upload.name;
        struct stat st;
        const bool exists = (lstat(path.c_str(), &st) == 0);
        if (exists && !replace) {
            error = "world " + upload.name + " already exists";
        } else if (!exists || removeTree(path, error)) {
            mkdir(LUANTI_WORLDS, 0755);
            if (!extractWorldZip(upload.data, upload.size, error)) {
                // Not half a world.
                std::string ignored;
                removeTree(path, ignored);
            }
        }
        free(upload.data);
        if (error.empty())
            std::cout << "emloop_upload_world: installed world " << upload.name << std::endl;
    }
    if (!error.empty())
        std::cout << "emloop_upload_world: " << error << std::endl;
    MAIN_THREAD_EM_ASM({
        emloop_upload_world_done($0, $1 ? UTF8ToString($1) : null);
    }, id, error.empty() ? nullptr : error.c_str());
}

void do_upload_world_discard(int id) {
    auto it = worldUploads.find(id);
    if (it != worldUploads.end()) {
        free(it->second.data);
        worldUploads.erase(it);
    }
}

bool isRegularFile(const std::string &path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

// A screenshot name the page sent back: one of the names listed, so a
// single path component, and a file.
bool validScreenshot(const std::string &name) {
    return validWorldName(name) && isRegularFile(LUANTI_SCREENSHOTS "/" + name);
}

void do_list_screenshots() {
    std::string joined;
    for (const std::string &name : listDir(LUANTI_SCREENSHOTS)) {
        if (!validScreenshot(name))
            continue;
        joined += name;
        joined.push_back('\n');
    }
    MAIN_THREAD_EM_ASM({
        emloop_screenshots_listed(UTF8ToString($0));
    }, joined.c_str());
}

void do_read_screenshot(int id, const std::string &name) {
    std::string data, error;
    if (!validScreenshot(name))
        error = "no screenshot named " + name;
    else if (!readWholeFile(LUANTI_SCREENSHOTS "/" + name, data))
        error = "could not read " + name;
    if (!error.empty())
        std::cout << "emloop_read_screenshot: " << error << std::endl;
    // Synchronous: the page copies the bytes out before this returns.
    MAIN_THREAD_EM_ASM({
        emloop_screenshot_read($0, $1, $2, $3 ? UTF8ToString($3) : null);
    }, id, data.data(), (int)data.size(), error.empty() ? nullptr : error.c_str());
}

void do_delete_screenshot(int id, const std::string &name) {
    std::string error;
    if (!validScreenshot(name))
        error = "no screenshot named " + name;
    else if (unlink((LUANTI_SCREENSHOTS "/" + name).c_str()) != 0)
        error = "could not delete " + name + ": " + strerror(errno);
    if (!error.empty())
        std::cout << "emloop_delete_screenshot: " << error << std::endl;
    MAIN_THREAD_EM_ASM({
        emloop_screenshot_deleted($0, $1 ? UTF8ToString($1) : null);
    }, id, error.empty() ? nullptr : error.c_str());
}

} // namespace

void emloop_list_screenshots() {
    servicePost([]() { do_list_screenshots(); });
}

void emloop_read_screenshot(int id, const char *name) {
    std::string screenshot(name ? name : "");
    servicePost([id, screenshot]() { do_read_screenshot(id, screenshot); });
}

void emloop_delete_screenshot(int id, const char *name) {
    std::string screenshot(name ? name : "");
    servicePost([id, screenshot]() { do_delete_screenshot(id, screenshot); });
}

void emloop_upload_world_check(int id, void *data, size_t size) {
    servicePost([id, data, size]() { do_upload_world_check(id, data, size); });
}

void emloop_upload_world_install(int id, int replace) {
    servicePost([id, replace]() { do_upload_world_install(id, replace != 0); });
}

void emloop_upload_world_discard(int id) {
    servicePost([id]() { do_upload_world_discard(id); });
}

void emloop_disk_usage(int id) {
    servicePost([id]() { do_disk_usage(id); });
}

void emloop_list_worlds() {
    servicePost([]() { do_list_worlds(); });
}

void emloop_zip_world(int id, const char *name) {
    std::string worldName(name ? name : "");
    servicePost([id, worldName]() { do_zip_world(id, worldName); });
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

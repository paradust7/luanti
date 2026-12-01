#include "mainloop.h"
#include "volume_backend.h"
#include "porting.h" // signal_handler_killstatus
#include <emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/wasmfs.h>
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

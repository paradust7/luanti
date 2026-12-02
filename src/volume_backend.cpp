// SPDX-License-Identifier: MIT
// Copyright (C) 2026 paradust

// A WasmFS backend that stores a directory tree in a SQLite database, which
// itself lives in a single OPFS file ("the volume").
//
// Layering, top to bottom:
//
//   POSIX calls ── WasmFS (fds, paths, dcache, locks)
//                    └─ VolDirectory / VolFile / VolSymlink   (this file)
//                         └─ SQLite, one connection    (page cache in wasm memory)
//                              └─ "luanti-volume" VFS  (this file)
//                                   └─ device worker   (static/volworker.js)
//                                        └─ FileSystemSyncAccessHandle on
//                                           OPFS "luanti.vol" + "-journal"
//
// Firefox only allows one sync access handle per file, and only the worker
// that opened it may use it, so all block I/O goes to one dedicated worker
// through a request slot in shared memory (futex wait/wake). SQLite runs on the
// calling thread; only page-cache misses and writes reach the device worker.
//
// Schema (PRAGMA user_version = 1):
//   nodes(ino PK, parent, name, mode, size, target, mtime)  unique (parent, name)
//     mtime is unused (always 0); see "Timestamps" below.
//   data(id PK, bytes)   id = ino * 2^24 + chunk index, chunks of CHUNK bytes
//
// Durability: writes go into one long-running transaction that a background
// thread commits every COMMIT_INTERVAL_MS, and the page commits when it is
// hidden or closed. A crash or killed tab loses at most the last interval of
// writes; SQLite's rollback journal keeps the volume itself consistent.
//
// Errors: if any read or write of the volume fails (most often because the
// browser's storage quota is used up), the in-memory tree WasmFS holds can no
// longer be trusted to match the database. Rather than let anything more be
// written, the volume is marked dead, nothing is committed again, and the page
// is told to stop every thread at once. Reloading rolls the volume back to the
// last commit, which loses at most the last few seconds of play.
//
// Timestamps are not stored. WasmFS keeps atime/mtime/ctime in its File objects
// and updates them in memory, so they are correct for changes made since the
// page loaded; a file not changed since then shows the time it was first
// looked up. Nothing in Luanti reads them.
//
// Space: the database uses incremental auto-vacuum. When enough of the file is
// free pages, the committer moves them to the end and truncates, a bounded
// number of pages at a time so that file access is never held up for long.

#ifdef __EMSCRIPTEN__

#include "volume_backend.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <emscripten.h>
#include <emscripten/threading.h>
#include <sqlite3.h>
#include <sys/stat.h>

// WasmFS internals (system/lib/wasmfs).
#include "backend.h"
#include "file.h"
#include "wasmfs.h"

using namespace wasmfs;

// From <emscripten/wasmfs.h>, which cannot be included alongside the internal
// headers because both define backend_t.
extern "C" int wasmfs_create_directory(char *path, mode_t mode, wasmfs::Backend *backend);

namespace {

constexpr int64_t CHUNK = 65536;
constexpr int64_t CHUNK_SHIFT_IDS = 24; // up to 2^24 chunks (1 TiB) per file
constexpr int COMMIT_INTERVAL_MS = 500;
constexpr int DB_PAGE_SIZE = 16384;
constexpr int CACHE_KIB = 65536;
constexpr int SCHEMA_VERSION = 1;

// Shrink once free pages make up at least SHRINK_MIN_FRACTION of the file and
// at least SHRINK_MIN_BYTES, SHRINK_STEP_PAGES at a time, checking every
// SHRINK_CHECK_MS.
constexpr double SHRINK_MIN_FRACTION = 0.25;
constexpr int64_t SHRINK_MIN_BYTES = 32 << 20;
constexpr int SHRINK_STEP_PAGES = 1024;
constexpr int SHRINK_CHECK_MS = 2000;

/////////////////////////////////////////////////////////////////////////////
// Device: request slot shared with static/volworker.js
/////////////////////////////////////////////////////////////////////////////

enum DevOp : int32_t { DEV_READ = 1, DEV_WRITE = 2, DEV_TRUNCATE = 3, DEV_SIZE = 4, DEV_FLUSH = 5 };

constexpr int DEV_ERROR_LEN = 256;

// Negative results from the device worker. Not errno values: those differ
// between JavaScript's idea of them and the WASI numbering the module uses.
constexpr int DEV_FAILED = -1;
constexpr int DEV_QUOTA = -2; // the origin's storage quota is used up

// Layout is mirrored in volworker.js. Do not reorder.
struct alignas(8) DevReq {
	int32_t state;    // 0 idle, 1 request posted, 2 done
	int32_t op;
	int32_t fid;      // 0 = database, 1 = journal
	int32_t result;   // bytes transferred, or DEV_FAILED / DEV_QUOTA
	int32_t ptr;
	int32_t len;
	double offset;    // byte offset; for DEV_SIZE the size is returned here
	int32_t ready;    // set by the worker: 1 ready, -1 failed
	int32_t pad;
	char error[DEV_ERROR_LEN]; // why the worker failed, NUL-terminated
};

DevReq g_req;
std::mutex g_devMutex;

struct DevStats {
	std::atomic<uint64_t> reads{0}, writes{0}, flushes{0}, other{0};
	std::atomic<uint64_t> readBytes{0}, writeBytes{0};
	std::atomic<uint64_t> waitUs{0};
} g_stats;

double devCall(int32_t op, int32_t fid, void *ptr, int32_t len, double offset)
{
	std::lock_guard<std::mutex> lock(g_devMutex);
	auto t0 = std::chrono::steady_clock::now();
	g_req.op = op;
	g_req.fid = fid;
	g_req.ptr = (int32_t)(intptr_t)ptr;
	g_req.len = len;
	g_req.offset = offset;
	g_req.result = 0;
	__atomic_store_n(&g_req.state, 1, __ATOMIC_SEQ_CST);
	emscripten_futex_wake(&g_req.state, 1);
	while (__atomic_load_n(&g_req.state, __ATOMIC_SEQ_CST) != 2)
		emscripten_futex_wait(&g_req.state, 1, INFINITY);
	double ret = (op == DEV_SIZE) ? g_req.offset : (double)g_req.result;
	__atomic_store_n(&g_req.state, 0, __ATOMIC_SEQ_CST);
	auto us = std::chrono::duration_cast<std::chrono::microseconds>(
			std::chrono::steady_clock::now() - t0).count();
	g_stats.waitUs += us;
	switch (op) {
	case DEV_READ: g_stats.reads++; g_stats.readBytes += len; break;
	case DEV_WRITE: g_stats.writes++; g_stats.writeBytes += len; break;
	case DEV_FLUSH: g_stats.flushes++; break;
	default: g_stats.other++; break;
	}
	return ret;
}

// Set once the volume can no longer be trusted. Checked, without taking any
// lock, at every entry point: from then on nothing reads or writes the volume.
std::atomic<bool> g_dead{false};

// Set once the volume is mounted. Errors before that are reported through
// emloop_fs_failed() by volume_mount() instead.
std::atomic<bool> g_mounted{false};

// Stops all use of the volume after a failed read or write, and has the page
// stop the module and tell the player. Does not return, except on the page's
// own thread, which must not block.
void storageFatal(const std::string &what)
{
	if (g_dead.exchange(true))
		return;
	std::string message = "Luanti was stopped because " + what + ". To protect your "
		"worlds, nothing more was saved; changes from the last few seconds are lost. "
		"Reload the page to continue.";
	std::cout << "volume: " << message << std::endl;
	MAIN_THREAD_ASYNC_EM_ASM({
		emloop_storage_error(UTF8ToString($0));
		_free($0);
	}, strdup(message.c_str()));
	if (emscripten_is_main_browser_thread())
		return;
	// Hold on to whatever locks this thread has until the page stops it.
	static int never = 0;
	for (;;)
		emscripten_futex_wait(&never, 0, INFINITY);
}

/////////////////////////////////////////////////////////////////////////////
// SQLite VFS over the device
/////////////////////////////////////////////////////////////////////////////

struct VolSqlFile {
	sqlite3_file base;
	int fid;
};

int xClose(sqlite3_file *) { return SQLITE_OK; }

int xRead(sqlite3_file *f, void *buf, int amt, sqlite3_int64 off)
{
	auto *vf = (VolSqlFile *)f;
	int n = (int)devCall(DEV_READ, vf->fid, buf, amt, (double)off);
	if (n < 0)
		return SQLITE_IOERR_READ;
	if (n < amt) {
		memset((char *)buf + n, 0, amt - n);
		return SQLITE_IOERR_SHORT_READ;
	}
	return SQLITE_OK;
}

int xWrite(sqlite3_file *f, const void *buf, int amt, sqlite3_int64 off)
{
	auto *vf = (VolSqlFile *)f;
	int n = (int)devCall(DEV_WRITE, vf->fid, (void *)buf, amt, (double)off);
	if (n == DEV_QUOTA)
		return SQLITE_FULL;
	return (n == amt) ? SQLITE_OK : SQLITE_IOERR_WRITE;
}

int xTruncate(sqlite3_file *f, sqlite3_int64 size)
{
	auto *vf = (VolSqlFile *)f;
	double r = devCall(DEV_TRUNCATE, vf->fid, nullptr, 0, (double)size);
	if (r == DEV_QUOTA)
		return SQLITE_FULL;
	return r < 0 ? SQLITE_IOERR_TRUNCATE : SQLITE_OK;
}

int xSync(sqlite3_file *f, int)
{
	auto *vf = (VolSqlFile *)f;
	double r = devCall(DEV_FLUSH, vf->fid, nullptr, 0, 0);
	if (r == DEV_QUOTA)
		return SQLITE_FULL;
	return r < 0 ? SQLITE_IOERR_FSYNC : SQLITE_OK;
}

int xFileSize(sqlite3_file *f, sqlite3_int64 *size)
{
	auto *vf = (VolSqlFile *)f;
	double s = devCall(DEV_SIZE, vf->fid, nullptr, 0, 0);
	if (s < 0)
		return SQLITE_IOERR_FSTAT;
	*size = (sqlite3_int64)s;
	return SQLITE_OK;
}

// One connection, one window: locking is a no-op. The page holds StorageLock
// before the volume is opened, so no other window can have it open.
int xLock(sqlite3_file *, int) { return SQLITE_OK; }
int xUnlock(sqlite3_file *, int) { return SQLITE_OK; }
int xCheckReservedLock(sqlite3_file *, int *out) { *out = 0; return SQLITE_OK; }
int xFileControl(sqlite3_file *, int, void *) { return SQLITE_NOTFOUND; }
int xSectorSize(sqlite3_file *) { return 4096; }
int xDeviceCharacteristics(sqlite3_file *) { return SQLITE_IOCAP_POWERSAFE_OVERWRITE; }

const sqlite3_io_methods g_ioMethods = {
	1, xClose, xRead, xWrite, xTruncate, xSync, xFileSize, xLock, xUnlock,
	xCheckReservedLock, xFileControl, xSectorSize, xDeviceCharacteristics,
	nullptr, nullptr, nullptr, nullptr, nullptr, nullptr
};

// The volume is exactly two files. Anything else SQLite asks about (a WAL, a
// super-journal) does not exist and cannot be created. Temporary files are
// never needed: temp_store is MEMORY.
int fidFor(const char *name)
{
	if (!name)
		return -1;
	if (strcmp(name, "luanti.vol") == 0)
		return 0;
	if (strcmp(name, "luanti.vol-journal") == 0)
		return 1;
	return -1;
}

int vfsOpen(sqlite3_vfs *, const char *name, sqlite3_file *f, int, int *outFlags)
{
	auto *vf = (VolSqlFile *)f;
	vf->base.pMethods = &g_ioMethods;
	vf->fid = fidFor(name);
	if (vf->fid < 0) {
		vf->base.pMethods = nullptr;
		return SQLITE_CANTOPEN;
	}
	if (outFlags)
		*outFlags = 0;
	return SQLITE_OK;
}

int vfsDelete(sqlite3_vfs *, const char *name, int)
{
	int fid = fidFor(name);
	if (fid != 1)
		return SQLITE_OK; // only the journal is ever deleted, as a truncate
	return devCall(DEV_TRUNCATE, fid, nullptr, 0, 0) < 0 ? SQLITE_IOERR_DELETE : SQLITE_OK;
}

int vfsAccess(sqlite3_vfs *, const char *name, int, int *out)
{
	int fid = fidFor(name);
	// A journal "exists" only while it holds something.
	*out = (fid == 0) || (fid == 1 && devCall(DEV_SIZE, 1, nullptr, 0, 0) > 0);
	return SQLITE_OK;
}

int vfsFullPathname(sqlite3_vfs *, const char *name, int n, char *out)
{
	snprintf(out, n, "%s", name);
	return SQLITE_OK;
}

sqlite3_vfs *g_defaultVfs = nullptr;
int vfsRandomness(sqlite3_vfs *, int n, char *out) { return g_defaultVfs->xRandomness(g_defaultVfs, n, out); }
int vfsSleep(sqlite3_vfs *, int us) { return g_defaultVfs->xSleep(g_defaultVfs, us); }
int vfsCurrentTime(sqlite3_vfs *, double *t) { return g_defaultVfs->xCurrentTime(g_defaultVfs, t); }
int vfsGetLastError(sqlite3_vfs *, int, char *) { return 0; }
int vfsCurrentTimeInt64(sqlite3_vfs *, sqlite3_int64 *t)
{
	return g_defaultVfs->xCurrentTimeInt64(g_defaultVfs, t);
}

sqlite3_vfs g_vfs = {
	2, sizeof(VolSqlFile), 512, nullptr, "luanti-volume", nullptr,
	vfsOpen, vfsDelete, vfsAccess, vfsFullPathname,
	nullptr, nullptr, nullptr, nullptr,
	vfsRandomness, vfsSleep, vfsCurrentTime, vfsGetLastError, vfsCurrentTimeInt64,
	nullptr, nullptr, nullptr
};

/////////////////////////////////////////////////////////////////////////////
// Database
/////////////////////////////////////////////////////////////////////////////

// Guards the connection and all backend state below. Lock order: a WasmFS file
// lock, then g_mu. Nothing takes a file lock while holding g_mu.
std::recursive_timed_mutex g_mu;
sqlite3 *g_db = nullptr;

// Takes g_mu, unless the volume is (or becomes, while waiting) dead. The
// thread that killed it never lets go of g_mu, so waiting without a limit
// would hang every other thread, the page's own included.
class VolLock {
	std::unique_lock<std::recursive_timed_mutex> lock;
public:
	bool ok = false;
	VolLock() : lock(g_mu, std::defer_lock)
	{
		while (!g_dead) {
			if (lock.try_lock_for(std::chrono::milliseconds(50))) {
				ok = !g_dead;
				if (!ok)
					lock.unlock();
				return;
			}
		}
	}
};
// Takes g_mu for the rest of the scope, or returns `ret` if the volume is dead.
#define VOL_LOCK(ret) VolLock volLock_; if (!volLock_.ok) return ret
bool g_inTxn = false;
std::chrono::steady_clock::time_point g_txnStart;
std::atomic<uint64_t> g_commits{0}, g_commitUs{0}, g_shrunkPages{0};

struct Stmt {
	sqlite3_stmt *s = nullptr;
	explicit Stmt(const char *sql) {
		if (sqlite3_prepare_v3(g_db, sql, -1, SQLITE_PREPARE_PERSISTENT, &s, nullptr) != SQLITE_OK) {
			std::cout << "volume: prepare failed: " << sqlite3_errmsg(g_db) << " in " << sql << std::endl;
			abort();
		}
	}
};

// Binds, steps and resets a prepared statement.
struct Q {
	sqlite3_stmt *s;
	explicit Q(Stmt &st) : s(st.s) {}
	~Q() { sqlite3_reset(s); sqlite3_clear_bindings(s); }
	Q &i(int idx, int64_t v) { sqlite3_bind_int64(s, idx, v); return *this; }
	Q &t(int idx, const std::string &v) { sqlite3_bind_text(s, idx, v.data(), (int)v.size(), SQLITE_TRANSIENT); return *this; }
	Q &b(int idx, const void *p, int n) { sqlite3_bind_blob(s, idx, p, n, SQLITE_STATIC); return *this; }
	int step() { return sqlite3_step(s); }
	int64_t col(int c) { return sqlite3_column_int64(s, c); }
};

#define STMT(var, sql) static Stmt var(sql)

// Why a SQLite result code `rc` from `doing` stopped the volume.
std::string describeFailure(int rc, const char *doing)
{
	if (rc == SQLITE_FULL)
		return std::string("the browser's storage for this site is full (while ") + doing + ")";
	return std::string("persistent storage failed while ") + doing + " (" + sqlite3_errstr(rc) + ")";
}

// A statement on the volume failed. Once mounted, that is fatal (see the top
// of this file); before then, volume_mount() reports it. Returns an errno for
// the caller in case it is still running.
int storageFailed(int rc, const char *doing)
{
	if (g_mounted)
		storageFatal(describeFailure(rc, doing));
	return rc == SQLITE_FULL ? -ENOSPC : -EIO;
}
int writeFailed(int rc, const char *what)
{
	return storageFailed(rc, (std::string("writing: ") + what).c_str());
}

bool exec(const char *sql)
{
	char *err = nullptr;
	if (sqlite3_exec(g_db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
		std::cout << "volume: " << sql << ": " << (err ? err : "?") << std::endl;
		sqlite3_free(err);
		return false;
	}
	return true;
}

int64_t queryInt(const char *sql)
{
	sqlite3_stmt *s;
	int64_t v = -1;
	if (sqlite3_prepare_v2(g_db, sql, -1, &s, nullptr) == SQLITE_OK) {
		if (sqlite3_step(s) == SQLITE_ROW)
			v = sqlite3_column_int64(s, 0);
		sqlite3_finalize(s);
	}
	return v;
}

void beginWrite()
{
	if (!g_inTxn) {
		int rc = sqlite3_exec(g_db, "BEGIN", nullptr, nullptr, nullptr);
		if (rc != SQLITE_OK) {
			storageFailed(rc, "starting a transaction");
			return;
		}
		g_inTxn = true;
		g_txnStart = std::chrono::steady_clock::now();
	}
}

void commitLocked()
{
	if (!g_inTxn)
		return;
	auto t0 = std::chrono::steady_clock::now();
	int rc = sqlite3_exec(g_db, "COMMIT", nullptr, nullptr, nullptr);
	if (rc != SQLITE_OK) {
		// Neither rolling back nor retrying would bring the volume back in
		// line with what WasmFS holds in memory.
		storageFailed(rc, "saving");
		return;
	}
	g_inTxn = false;
	g_commits++;
	g_commitUs += std::chrono::duration_cast<std::chrono::microseconds>(
			std::chrono::steady_clock::now() - t0).count();
}

int64_t chunkId(int64_t ino, int64_t idx) { return (ino << CHUNK_SHIFT_IDS) + idx; }

int deleteData(int64_t ino, int64_t fromChunk)
{
	STMT(st, "DELETE FROM data WHERE id >= ? AND id < ?");
	int rc = Q(st).i(1, chunkId(ino, fromChunk)).i(2, chunkId(ino + 1, 0)).step();
	return rc == SQLITE_DONE ? 0 : writeFailed(rc, "delete");
}

int deleteNode(int64_t ino)
{
	if (int err = deleteData(ino, 0))
		return err;
	STMT(st, "DELETE FROM nodes WHERE ino = ?");
	int rc = Q(st).i(1, ino).step();
	return rc == SQLITE_DONE ? 0 : writeFailed(rc, "delete");
}

int setNodeSize(int64_t ino, int64_t size)
{
	STMT(st, "UPDATE nodes SET size = ? WHERE ino = ?");
	int rc = Q(st).i(1, size).i(2, ino).step();
	return rc == SQLITE_DONE ? 0 : writeFailed(rc, "resize");
}

// Reads chunk `idx` of `ino` into `out` (resized to the stored length).
// Returns 1 if it is stored, 0 if it is a hole, or a negative errno.
int readChunk(int64_t ino, int64_t idx, std::vector<uint8_t> &out)
{
	STMT(st, "SELECT bytes FROM data WHERE id = ?");
	Q q(st);
	q.i(1, chunkId(ino, idx));
	int rc = q.step();
	if (rc != SQLITE_ROW) {
		out.clear();
		return rc == SQLITE_DONE ? 0 : storageFailed(rc, "reading");
	}
	const void *p = sqlite3_column_blob(q.s, 0);
	int n = sqlite3_column_bytes(q.s, 0);
	out.assign((const uint8_t *)p, (const uint8_t *)p + n);
	return 1;
}

int writeChunk(int64_t ino, int64_t idx, const uint8_t *p, int n)
{
	STMT(st, "INSERT OR REPLACE INTO data(id, bytes) VALUES (?, ?)");
	int rc = Q(st).i(1, chunkId(ino, idx)).b(2, p, n).step();
	return rc == SQLITE_DONE ? 0 : writeFailed(rc, "write");
}

/////////////////////////////////////////////////////////////////////////////
// Live data files
/////////////////////////////////////////////////////////////////////////////

class VolFile;

// The data file objects handed to WasmFS, by inode, so that unlinking one that
// is still open can leave it alive until its last close. Guarded by g_mu.
std::map<int64_t, std::weak_ptr<VolFile>> g_files;

// Moves free pages to the end of the file and truncates them away, a bounded
// number at a time, once enough of the file is free.
void maybeShrink()
{
	VOL_LOCK();
	if (g_inTxn)
		return; // only between transactions, so that commits stay small
	int64_t pages = queryInt("PRAGMA page_count");
	int64_t freePages = queryInt("PRAGMA freelist_count");
	if (pages <= 0 || freePages <= 0)
		return;
	if (freePages * DB_PAGE_SIZE < SHRINK_MIN_BYTES ||
			freePages < pages * SHRINK_MIN_FRACTION)
		return;
	std::string sql = "PRAGMA incremental_vacuum(" + std::to_string(SHRINK_STEP_PAGES) + ")";
	beginWrite();
	int rc = sqlite3_exec(g_db, sql.c_str(), nullptr, nullptr, nullptr);
	if (rc != SQLITE_OK) {
		storageFailed(rc, "shrinking");
		return;
	}
	commitLocked();
	g_shrunkPages += std::min<int64_t>(freePages, SHRINK_STEP_PAGES);
}

/////////////////////////////////////////////////////////////////////////////
// WasmFS classes
/////////////////////////////////////////////////////////////////////////////

class VolFile : public DataFile {
public:
	int64_t ino;
	int64_t size;
	int openCount = 0;
	bool orphan = false;

	VolFile(mode_t mode, backend_t backend, int64_t ino, int64_t size)
		: DataFile(mode, backend), ino(ino), size(size) {}

private:
	off_t getSize() override { return size; }

	int open(oflags_t) override
	{
		VOL_LOCK(-EIO);
		openCount++;
		return 0;
	}

	int close() override
	{
		VOL_LOCK(0);
		if (--openCount == 0 && orphan) {
			beginWrite();
			deleteNode(ino);
			g_files.erase(ino);
		}
		return 0;
	}

	ssize_t read(uint8_t *buf, size_t len, off_t offset) override
	{
		VOL_LOCK(-EIO);
		if (offset >= size)
			return 0;
		size_t total = std::min<int64_t>(len, size - offset);
		size_t done = 0;
		STMT(st, "SELECT bytes FROM data WHERE id = ?");
		while (done < total) {
			int64_t pos = offset + done;
			int64_t idx = pos / CHUNK;
			int64_t within = pos % CHUNK;
			size_t want = std::min<int64_t>(total - done, CHUNK - within);
			Q q(st);
			q.i(1, chunkId(ino, idx));
			size_t have = 0;
			int rc = q.step();
			if (rc == SQLITE_ROW) {
				const uint8_t *p = (const uint8_t *)sqlite3_column_blob(q.s, 0);
				int64_t n = sqlite3_column_bytes(q.s, 0);
				if (within < n) {
					have = std::min<int64_t>(want, n - within);
					memcpy(buf + done, p + within, have);
				}
			} else if (rc != SQLITE_DONE) {
				return storageFailed(rc, "reading");
			}
			if (have < want)
				memset(buf + done + have, 0, want - have); // hole or short chunk
			done += want;
		}
		return total;
	}

	ssize_t write(const uint8_t *buf, size_t len, off_t offset) override
	{
		VOL_LOCK(-EIO);
		beginWrite();
		std::vector<uint8_t> chunk;
		size_t done = 0;
		while (done < len) {
			int64_t pos = offset + done;
			int64_t idx = pos / CHUNK;
			int64_t within = pos % CHUNK;
			size_t n = std::min<int64_t>(len - done, CHUNK - within);
			int64_t chunkStart = idx * CHUNK;
			// Bytes of this chunk that the file holds after the write.
			int64_t newEnd = std::min<int64_t>(CHUNK,
					std::max<int64_t>(size, pos + n) - chunkStart);
			int err;
			if (within == 0 && (int64_t)n == newEnd) {
				err = writeChunk(ino, idx, buf + done, (int)n); // whole chunk replaced
			} else {
				if (int have = readChunk(ino, idx, chunk); have < 0)
					return done ? (ssize_t)done : have;
				if ((int64_t)chunk.size() < newEnd)
					chunk.resize(newEnd, 0);
				memcpy(chunk.data() + within, buf + done, n);
				err = writeChunk(ino, idx, chunk.data(), (int)chunk.size());
			}
			if (err)
				return done ? (ssize_t)done : err;
			done += n;
			if (pos + (int64_t)n > size) {
				size = pos + n;
				if ((err = setNodeSize(ino, size)))
					return err;
			}
		}
		return len;
	}

	int setSize(off_t newSize) override
	{
		VOL_LOCK(-EIO);
		if (newSize == size)
			return 0;
		beginWrite();
		if (newSize < size) {
			int64_t keep = (newSize + CHUNK - 1) / CHUNK;
			if (int err = deleteData(ino, keep))
				return err;
			if (newSize % CHUNK) {
				std::vector<uint8_t> chunk;
				int64_t last = newSize / CHUNK;
				int have = readChunk(ino, last, chunk);
				if (have < 0)
					return have;
				if (have && (int64_t)chunk.size() > newSize % CHUNK) {
					chunk.resize(newSize % CHUNK);
					if (int err = writeChunk(ino, last, chunk.data(), (int)chunk.size()))
						return err;
				}
			}
		}
		// Growing leaves a hole, which reads as zeros.
		if (int err = setNodeSize(ino, newSize))
			return err;
		size = newSize;
		return 0;
	}

	// Durability comes from the periodic commit, not from fsync: committing
	// on every fsync would make each SQLite write in a world cost two device
	// flushes.
	int flush() override { return 0; }
};

class VolSymlink : public Symlink {
public:
	int64_t ino;
	std::string target;
	VolSymlink(backend_t backend, int64_t ino, std::string target)
		: Symlink(backend), ino(ino), target(std::move(target)) {}
	std::string getTarget() const override { return target; }
};

int64_t inoOf(const std::shared_ptr<File> &f);

class VolDirectory : public Directory {
public:
	int64_t ino;
	VolDirectory(mode_t mode, backend_t backend, int64_t ino)
		: Directory(mode, backend), ino(ino) {}

private:
	std::shared_ptr<File> makeFile(int64_t cino, int64_t mode, int64_t size, const char *target)
	{
		if (S_ISDIR(mode))
			return std::make_shared<VolDirectory>(mode & 07777, getBackend(), cino);
		if (S_ISLNK(mode))
			return std::make_shared<VolSymlink>(getBackend(), cino, target ? target : "");
		auto f = std::make_shared<VolFile>(mode & 07777, getBackend(), cino, size);
		g_files[cino] = f;
		return f;
	}

	std::shared_ptr<File> getChild(const std::string &name) override
	{
		VOL_LOCK(nullptr);
		STMT(st, "SELECT ino, mode, size, target FROM nodes WHERE parent = ? AND name = ?");
		Q q(st);
		q.i(1, ino).t(2, name);
		int rc = q.step();
		if (rc != SQLITE_ROW) {
			if (rc != SQLITE_DONE)
				storageFailed(rc, "reading");
			return nullptr;
		}
		return makeFile(q.col(0), q.col(1), q.col(2), (const char *)sqlite3_column_text(q.s, 3));
	}

	int64_t insertNode(const std::string &name, int64_t mode, const std::string *target)
	{
		beginWrite();
		STMT(st, "INSERT INTO nodes(parent, name, mode, size, target) VALUES (?, ?, ?, 0, ?)");
		Q q(st);
		q.i(1, ino).t(2, name).i(3, mode);
		if (target)
			q.t(4, *target);
		int rc = q.step();
		if (rc != SQLITE_DONE) {
			writeFailed(rc, "create");
			return -1;
		}
		return sqlite3_last_insert_rowid(g_db);
	}

	std::shared_ptr<DataFile> insertDataFile(const std::string &name, mode_t mode) override
	{
		VOL_LOCK(nullptr);
		int64_t cino = insertNode(name, S_IFREG | (mode & 07777), nullptr);
		if (cino < 0)
			return nullptr;
		auto f = std::make_shared<VolFile>(mode, getBackend(), cino, 0);
		g_files[cino] = f;
		return f;
	}

	std::shared_ptr<Directory> insertDirectory(const std::string &name, mode_t mode) override
	{
		VOL_LOCK(nullptr);
		int64_t cino = insertNode(name, S_IFDIR | (mode & 07777), nullptr);
		if (cino < 0)
			return nullptr;
		return std::make_shared<VolDirectory>(mode, getBackend(), cino);
	}

	std::shared_ptr<Symlink> insertSymlink(const std::string &name, const std::string &target) override
	{
		VOL_LOCK(nullptr);
		int64_t cino = insertNode(name, S_IFLNK | 0777, &target);
		if (cino < 0)
			return nullptr;
		return std::make_shared<VolSymlink>(getBackend(), cino, target);
	}

	// Unlinks `cino`. A data file that is still open lives on, nameless, until
	// its last close.
	int unlinkIno(int64_t cino)
	{
		auto it = g_files.find(cino);
		if (it != g_files.end()) {
			auto vf = it->second.lock();
			if (vf && vf->openCount > 0) {
				vf->orphan = true;
				STMT(st, "UPDATE nodes SET parent = 0, name = 'orphan:' || ino WHERE ino = ?");
				int rc = Q(st).i(1, cino).step();
				return rc == SQLITE_DONE ? 0 : writeFailed(rc, "unlink");
			}
			g_files.erase(it);
		}
		return deleteNode(cino);
	}

	int insertMove(const std::string &name, std::shared_ptr<File> file) override
	{
		VOL_LOCK(-EIO);
		int64_t moving = inoOf(file);
		if (moving < 0)
			return -EXDEV;
		beginWrite();
		STMT(find, "SELECT ino FROM nodes WHERE parent = ? AND name = ?");
		{
			Q q(find);
			q.i(1, ino).t(2, name);
			int rc = q.step();
			if (rc != SQLITE_ROW && rc != SQLITE_DONE)
				return storageFailed(rc, "reading");
			if (rc == SQLITE_ROW) {
				int64_t existing = q.col(0);
				if (existing == moving)
					return 0;
				// WasmFS has checked that replacing it is allowed.
				if (int err = unlinkIno(existing))
					return err;
			}
		}
		STMT(mv, "UPDATE nodes SET parent = ?, name = ? WHERE ino = ?");
		int rc = Q(mv).i(1, ino).t(2, name).i(3, moving).step();
		return rc == SQLITE_DONE ? 0 : writeFailed(rc, "rename");
	}

	int removeChild(const std::string &name) override
	{
		VOL_LOCK(-EIO);
		STMT(find, "SELECT ino FROM nodes WHERE parent = ? AND name = ?");
		int64_t cino;
		{
			Q q(find);
			q.i(1, ino).t(2, name);
			int rc = q.step();
			if (rc != SQLITE_ROW)
				return rc == SQLITE_DONE ? 0 : storageFailed(rc, "reading");
			cino = q.col(0);
		}
		beginWrite();
		return unlinkIno(cino);
	}

	ssize_t getNumEntries() override
	{
		VOL_LOCK(-EIO);
		STMT(st, "SELECT count(*) FROM nodes WHERE parent = ?");
		Q q(st);
		q.i(1, ino);
		int rc = q.step();
		if (rc != SQLITE_ROW)
			return storageFailed(rc, "reading");
		return q.col(0);
	}

	MaybeEntries getEntries() override
	{
		VOL_LOCK({-EIO});
		STMT(st, "SELECT name, mode, ino FROM nodes WHERE parent = ?");
		Q q(st);
		q.i(1, ino);
		std::vector<Directory::Entry> entries;
		int rc;
		while ((rc = q.step()) == SQLITE_ROW) {
			int64_t mode = q.col(1);
			File::FileKind kind = S_ISDIR(mode) ? File::DirectoryKind
					: S_ISLNK(mode) ? File::SymlinkKind : File::DataFileKind;
			entries.push_back({(const char *)sqlite3_column_text(q.s, 0), kind, (ino_t)q.col(2)});
		}
		if (rc != SQLITE_DONE)
			return {storageFailed(rc, "reading")};
		return {entries};
	}
};

int64_t inoOf(const std::shared_ptr<File> &f)
{
	if (auto d = f->dynCast<Directory>())
		return std::static_pointer_cast<VolDirectory>(d)->ino;
	if (auto df = f->dynCast<DataFile>())
		return std::static_pointer_cast<VolFile>(df)->ino;
	if (auto s = f->dynCast<Symlink>())
		return std::static_pointer_cast<VolSymlink>(s)->ino;
	return -1;
}

class VolBackend : public Backend {
public:
	std::shared_ptr<DataFile> createFile(mode_t) override { return nullptr; }
	std::shared_ptr<Directory> createDirectory(mode_t mode) override
	{
		return std::make_shared<VolDirectory>(mode, this, 1);
	}
	std::shared_ptr<Symlink> createSymlink(std::string) override { return nullptr; }
};

void committerLoop()
{
	auto lastShrinkCheck = std::chrono::steady_clock::now();
	for (;;) {
		std::this_thread::sleep_for(std::chrono::milliseconds(COMMIT_INTERVAL_MS / 2));
		{
			VolLock lock;
			if (!lock.ok)
				return; // the volume is dead; nothing is ever committed again
			if (g_inTxn && std::chrono::steady_clock::now() - g_txnStart >=
					std::chrono::milliseconds(COMMIT_INTERVAL_MS))
				commitLocked();
		}
		auto now = std::chrono::steady_clock::now();
		if (now - lastShrinkCheck >= std::chrono::milliseconds(SHRINK_CHECK_MS)) {
			lastShrinkCheck = now;
			maybeShrink();
		}
	}
}

// Creates the schema in a new volume, or checks that an existing one is a
// volume this code understands. Returns an empty string on success.
std::string prepareSchema()
{
	int64_t version = queryInt("PRAGMA user_version");
	int64_t tables = queryInt("SELECT count(*) FROM sqlite_master");
	if (tables < 0)
		return std::string("the volume could not be read: ") + sqlite3_errmsg(g_db);
	if (tables == 0) {
		// A new volume. These only take effect before the first table exists.
		exec(("PRAGMA page_size = " + std::to_string(DB_PAGE_SIZE)).c_str());
		exec("PRAGMA auto_vacuum = INCREMENTAL");
		bool ok = exec("BEGIN") &&
			exec("CREATE TABLE nodes(ino INTEGER PRIMARY KEY, parent INTEGER NOT NULL,"
				" name TEXT NOT NULL, mode INTEGER NOT NULL, size INTEGER NOT NULL,"
				" target TEXT, mtime REAL NOT NULL DEFAULT 0)") &&
			exec("CREATE UNIQUE INDEX nodes_by_name ON nodes(parent, name)") &&
			exec("CREATE TABLE data(id INTEGER PRIMARY KEY, bytes BLOB NOT NULL)") &&
			exec("INSERT INTO nodes VALUES (1, -1, '', 16895, 0, NULL, 0)") &&
			exec(("PRAGMA user_version = " + std::to_string(SCHEMA_VERSION)).c_str()) &&
			exec("COMMIT");
		if (!ok)
			return std::string("could not create the volume: ") + sqlite3_errmsg(g_db);
		return "";
	}
	if (version != SCHEMA_VERSION)
		return "the volume was made by an incompatible version (schema " +
			std::to_string(version) + ", expected " + std::to_string(SCHEMA_VERSION) + ")";
	if (queryInt("PRAGMA auto_vacuum") != 2)
		std::cout << "volume: auto_vacuum is off; this volume will not shrink" << std::endl;
	return "";
}

} // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE void *volume_req_addr() { return &g_req; }

// Commits any pending writes now. Safe to call from any thread, including the
// page's, which does so when it is hidden or closed.
EMSCRIPTEN_KEEPALIVE void volume_sync()
{
	if (!g_db)
		return;
	VOL_LOCK();
	commitLocked();
}

// Counters for benchmarking, printed to stdout.
EMSCRIPTEN_KEEPALIVE void volume_print_stats()
{
	VOL_LOCK();
	std::cout << "VOLSTATS {\"devReads\":" << g_stats.reads << ",\"devWrites\":" << g_stats.writes
		<< ",\"devFlushes\":" << g_stats.flushes << ",\"devOther\":" << g_stats.other
		<< ",\"readMB\":" << g_stats.readBytes / 1e6 << ",\"writeMB\":" << g_stats.writeBytes / 1e6
		<< ",\"devWaitMs\":" << g_stats.waitUs / 1000 << ",\"commits\":" << g_commits
		<< ",\"commitMs\":" << g_commitUs / 1000 << ",\"shrunkPages\":" << g_shrunkPages
		<< ",\"pages\":" << queryInt("PRAGMA page_count")
		<< ",\"freePages\":" << queryInt("PRAGMA freelist_count") << "}" << std::endl;
}

} // extern "C"

double volume_file_bytes()
{
	if (!g_mounted || g_dead)
		return -1;
	const double db = devCall(DEV_SIZE, 0, nullptr, 0, 0);
	const double journal = devCall(DEV_SIZE, 1, nullptr, 0, 0);
	if (db < 0 || journal < 0)
		return -1;
	return db + journal;
}

bool volume_mount(const char *path, std::string &error)
{
	// The page starts the device worker; wait for it to open the files.
	auto t0 = std::chrono::steady_clock::now();
	while (__atomic_load_n(&g_req.ready, __ATOMIC_SEQ_CST) == 0)
		emscripten_futex_wait(&g_req.ready, 0, 100);
	if (g_req.ready < 0) {
		g_req.error[DEV_ERROR_LEN - 1] = 0;
		error = std::string("could not open the volume: ") + g_req.error;
		return false;
	}

	g_defaultVfs = sqlite3_vfs_find(nullptr);
	sqlite3_vfs_register(&g_vfs, 0);
	if (sqlite3_open_v2("luanti.vol", &g_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
			SQLITE_OPEN_NOMUTEX, g_vfs.zName) != SQLITE_OK) {
		error = std::string("could not open the volume: ") + sqlite3_errmsg(g_db);
		return false;
	}
	std::lock_guard<std::recursive_timed_mutex> l(g_mu);
	exec("PRAGMA locking_mode = EXCLUSIVE");
	exec("PRAGMA journal_mode = TRUNCATE");
	exec("PRAGMA synchronous = NORMAL");
	exec(("PRAGMA cache_size = -" + std::to_string(CACHE_KIB)).c_str());
	exec("PRAGMA temp_store = MEMORY");
	error = prepareSchema();
	if (!error.empty())
		return false;

	// Files that were unlinked while open when the page last closed.
	exec("BEGIN");
	{
		sqlite3_stmt *s;
		sqlite3_prepare_v2(g_db, "SELECT ino FROM nodes WHERE parent = 0", -1, &s, nullptr);
		std::vector<int64_t> orphans;
		while (sqlite3_step(s) == SQLITE_ROW)
			orphans.push_back(sqlite3_column_int64(s, 0));
		sqlite3_finalize(s);
		for (int64_t o : orphans)
			deleteNode(o);
	}
	if (!exec("COMMIT")) {
		error = std::string("could not write to the volume: ") + sqlite3_errmsg(g_db);
		return false;
	}

	backend_t backend = wasmFS.addBackend(std::make_unique<VolBackend>());
	if (wasmfs_create_directory((char *)path, 0777, backend) != 0) {
		error = std::string("could not mount the volume at ") + path;
		return false;
	}
	g_mounted = true;
	std::thread(committerLoop).detach();
	auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - t0).count();
	std::cout << "volume: mounted at " << path << " in " << ms << " ms ("
		<< queryInt("SELECT count(*) FROM nodes") << " nodes, "
		<< queryInt("PRAGMA page_count") * DB_PAGE_SIZE / 1000000 << " MB)" << std::endl;
	return true;
}

#endif // __EMSCRIPTEN__

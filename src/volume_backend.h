// SPDX-License-Identifier: MIT
// Copyright (C) 2026 paradust

#pragma once

#ifdef __EMSCRIPTEN__

// A WasmFS backend that keeps a whole directory tree inside one SQLite database
// ("the volume"), stored as a single file in the origin private file system.
//
// The page must have started static/volworker.js with the module's memory and
// the address from volume_req_addr() before volume_mount() is called: that
// worker owns the OPFS file and performs every block read and write.

#include <string>

// Mounts the volume at `path`. Blocks until the device worker has opened the
// volume's files. Returns true on success; otherwise `error` says why.
bool volume_mount(const char *path, std::string &error);

#endif

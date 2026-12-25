/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>

/*
 * Pin the real filesystem root for fs_open_root.  Payload sandboxes do not
 * always expose /devlog, so this briefly switches the process root (the same
 * technique used by the SDK's list_files sample).
 *
 * Call it once, before any other thread exists: the SDK's kernel read/write
 * primitive keeps its target address in shared state, so two threads using it
 * at the same time write to the wrong kernel address and panic the console.
 * Being killed while the root is switched is just as bad.
 */
bool fs_pin_root(void);

/* Open an absolute path, falling back to the pinned root. Thread safe. */
int fs_open_root(const char *path, int flags);

/* Validate a directory entry name for safe use in a destination path. */
bool fs_safe_name(const char *name);

bool fs_has_suffix(const char *string, const char *suffix);

/* Temporary files are written as "<name>.tmp" or "<name>.part" and renamed when complete. */
bool fs_is_temp_name(const char *name);
void fs_strip_temp_suffixes(char *name);

bool fs_looks_like_video(const char *name);
bool fs_looks_like_dump(const char *name);

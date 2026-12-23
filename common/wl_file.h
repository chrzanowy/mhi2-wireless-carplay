/* SPDX-License-Identifier: GPL-3.0-or-later
 * Small files that other programs read while they are rewritten: the whole new content goes to a temporary file beside the target,
 * then one rename puts it in place. A reader sees the old or the new file, never a part.
 *
 * Why: some fifteen private copies of this treated errors differently (a descriptor closed twice, a short write taken for a
 * success, errno lost before it was logged), and a caller that takes a failed write for a done one leaves its reader waiting.
 *
 * Every function returns 0, or -1 with the errno of the step that failed; after -1 the target is as it was, no temporary file is
 * left and nothing stays open. The caller must act on -1: say so, and try again later or give up on purpose.
 *
 * Rules:
 *  - The temporary file is always made new (one left by a crash is removed first), so the mode is `mode` less the umask, whatever
 *    was there, and a link at that name is never followed.
 *  - A temporary name has one writer at a time: with two, one renames what the other has just begun. A file that two programs or
 *    threads write needs a name of its own for each (wl_file_replace_via; bt-release is written by airplayd and wlcpd).
 *  - sync = WL_FILE_SYNC only for a file on flash whose loss matters: it costs flash writes and time. All else WL_FILE_NOSYNC.
 *  - No directory is made and nothing is tried again here: how long a caller may block, and what it does next, is its own matter.
 *  - Logs and other appended files do not belong here, nor pid files (they are claimed with O_EXCL, not replaced).
 *
 * A .c file, not header only as wl_clock.h: airplayd and wlcpd link it like any other source (as ../wlcpd/wlcp_log.c). bthook must
 * not import rename and keeps its own writers. */
#ifndef WL_FILE_H
#define WL_FILE_H

#include <stddef.h>
#include <sys/types.h>

typedef enum { WL_FILE_NOSYNC = 0, WL_FILE_SYNC = 1 } wl_file_sync;

/* path gets these n bytes, through <path>.new */
int wl_file_replace(const char *path, const void *data, size_t n, mode_t mode, wl_file_sync sync);

/* the same through a temporary name of the caller's, where a contract or a second writer asks for one (same directory as path) */
int wl_file_replace_via(const char *tmp, const char *path, const void *data, size_t n, mode_t mode, wl_file_sync sync);

/* only the first half: tmp is there with these n bytes, or not at all. The caller puts it in place itself (link: never over an
 * existing file) */
int wl_file_create(const char *tmp, const void *data, size_t n, mode_t mode, wl_file_sync sync);

#endif

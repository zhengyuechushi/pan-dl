/* A start-up trail on disk.
 *
 * When the console shows no process there is normally nothing to go on: the
 * payload's stdout goes to the loader, and a crash before the first notification
 * produces no notification. This writes each step to a file in the data
 * directory, which the FTP server can read, so "it did not start" can be split
 * into "it never loaded", "it died before serving" and "it is serving on another
 * port".
 *
 * Writes are open/write/close rather than stdio on purpose: a buffered stream
 * would lose exactly the last line before a crash, which is the only line worth
 * having.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 3, or (at your option) any
 * later version.
 */

#ifndef BOOT_H
#define BOOT_H

#include <stddef.h>

/* One line, with a readable timestamp. Safe to call before anything else is
 * initialised: it creates the directory if it has to. Never aborts on failure —
 * a payload that cannot write its own log still has work to do. */
void boot_trace(const char *fmt, ...);

/* Rewrites the log once per start, before the first line of this run: the
 * newest few sections stay, a header for this run is added, and a pre-0.13.5
 * boot.log.old is folded in and removed. Called from the asset constructor (so
 * even its own line is inside this run's section) and again from main; the
 * first call wins and the rest are no-ops. */
void boot_reset(void);

/* Called once from main, before boot_reset: renames the 0.12 data directory to
 * the one this build uses. A rename, not a copy, and only when the destination
 * is absent - an upgrade must keep the queue and both login cookies, and a
 * second boot must not touch either directory again. */
void boot_migrate_data_dir(void);

/* Crash handlers. A segfault otherwise looks the same as "the loader refused
 * the file". Installed from main; not async-perfect, but the only code it runs
 * is a couple of writes. */
void boot_watch_signals(void);

#endif /* BOOT_H */

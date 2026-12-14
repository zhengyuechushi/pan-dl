#pragma once

#include <stddef.h>

/* The download queue.
 *
 * One task is one URL to one file. Tasks run in their own detached threads, at
 * most DL_DEFAULT_LIMIT at a time per source, because a console downloading six
 * files at once is slower than three and much harder to explain when it fails.
 *
 * Resuming is the whole point of the file layout: bytes go to "<name>.part"
 * and the file is renamed only after fsync succeeds, so an interrupted download
 * leaves something that can be continued rather than a truncated file that
 * looks complete. A re-added URL whose final file already exists is reported as
 * done instead of downloaded again. */

#define DL_QUEUED 0
#define DL_RUNNING 1
#define DL_DONE 2
#define DL_FAILED 3
#define DL_CANCELED 4
/* Finished once, but the file is no longer on disk. Its own state, because the
 * task did not fail at anything - calling it "失败" makes a user look for a
 * network problem that does not exist. Re-adding the URL queues it again. */
#define DL_MISSING 5
/* Stopped on purpose, keeping the .part file so it can be resumed later. Its
 * own state: a paused task is not "canceled" (the bytes stay) and not "queued"
 * (it must not start on its own until the user says so). */
#define DL_PAUSED 6

#define DL_MAX 64
/* Default number of simultaneous downloads, per source. Tunable at runtime via
 * dl_set_limit / the settings endpoint; 3 at once was more than a console
 * wants, so the default is 2 and the user can pick for each page. */
#define DL_DEFAULT_LIMIT 2

/* Multi-connection segmented download. A Quark CDN throttles a single
 * connection, so one big file crawled at ~100 KB/s while the working exFAT
 * build, which fetches ranges over 8 parallel connections, saturates the link.
 * A file this size or larger is split into SEG_BYTES ranges fetched SEG_CONNS
 * at a time; anything smaller stays on the single-connection path.
 *
 * 4 MiB, not 32: the console stayed at 32 because a range that is not finished
 * is a range whose bytes a pause cannot claim, and eight connections sharing a
 * slow link spend a very long time with all eight halfway through a 32 MiB
 * range. A pause then saves nothing at all - measured on a 448 MB file: 0 of 14
 * ranges in 17 seconds, which is why 继续 restarted from zero no matter how the
 * progress was recorded. At 4 MiB a range lands in a few seconds, so a stop
 * always has something to keep, and a stop that costs at most four in-flight
 * ranges costs 16 MB instead of 256 MB. */
#define SEG_BYTES (4LL * 1024 * 1024)   /* bytes per range */
#define SEG_CONNS 8                     /* parallel connections per file */
#define SEG_MIN_BYTES (2 * SEG_BYTES)   /* split only above this */

/* Baidu is the opposite case, and the reason this is now per source. A quark
 * CDN throttles one connection, so eight ranges are how a four-gigabyte file
 * saturates the link; baidu throttles the account, so ranges past a dozen buy
 * almost nothing. Sixteen measured ~46 MB/s on a gigabit line, twelve lands a
 * few percent under and looks like far less traffic to the risk control. */
#define SEG_CONNS_BD 12

/* One baidu file at a time. Two files at sixteen ranges each is 32 concurrent
 * requests to a single account, which is the pattern that gets an account
 * flagged; the speed that buys is not worth the account. */
#define DL_DEFAULT_LIMIT_BD 1

/* What a baidu CDN request has to look like.
 *
 * Not the browser UA and not the console's: a link minted for the netdisk
 * client answers 403 to anything else, and pan.baidu.com - the value the
 * official OAuth path wants - is the wrong one for a cookie session. Getting
 * this backwards is the single easiest way to make a download fail with no
 * explanation.
 *
 * The value itself lives in baidu.h, next to the listing UA it is the opposite
 * of, because the two are only meaningful as a pair. dl.c includes that header
 * for exactly this constant. */

/* Loads the persisted queue and settings, creating the data directory. */
int dl_init(const char *data_dir);

/* Where downloads land when the user has not chosen a directory. Persisted, and
 * a real subdirectory rather than /data/homebrew itself: that directory holds
 * the installed payloads, and mixing downloaded films into it makes both lists
 * unreadable. */
#define DL_DEFAULT_DIR "/data/homebrew/Pandownload"

/* What 0.12.1 and earlier used. A settings file holding exactly this value is
 * migrated to DL_DEFAULT_DIR once, on load; anything else was picked by the
 * user and is left alone. */
#define DL_LEGACY_DIR "/data/homebrew"

/* The default until 0.13 renamed the product. Same rule as DL_LEGACY_DIR: only
 * the exact value moves, and only once - and because the folder may already
 * hold downloaded files, dl_init renames the directory itself rather than
 * pointing a new path at an empty one. */
#define DL_PREV_DIR "/data/homebrew/Quarkdownload"

/* Default destination. Persisted; defaults to DL_DEFAULT_DIR. */
const char *dl_default_dir(void);
int dl_set_default_dir(const char *dir, char *err, size_t cap);

/* Queues one URL. `name` and `dir` may be NULL to use the URL's basename and
 * the default directory. Returns the task id, or -1 with err filled in.
 *
 * `fid` is optional: when set (a quark file id rather than a pasted link), the
 * queue stores the fid and mints a fresh direct link when the download actually
 * starts, so a file that waits behind several large downloads is never handed
 * an expired signature. `url` may then be empty.
 *
 * Re-adding a URL that is still queued or running returns its id and changes
 * nothing; re-adding one that has finished, failed or been canceled runs it
 * again, which resumes from the .part file when one is there. */
int dl_add(const char *url, const char *fid, const char *name, const char *dir,
           char *err, size_t cap);

/* The same queue, told which surface the task came from. dl_add keeps its
 * three-argument shape and infers the source the old way (a fid means the
 * drive, a bare URL means a pasted link) so none of the existing call sites -
 * or the CI steps that grep them - had to change. Baidu calls this one, because
 * a baidu fs_id looks exactly like a quark fid and cannot be guessed. */
int dl_add_src(const char *url, const char *fid, const char *name,
               const char *dir, int src, char *err, size_t cap);

/* The session a quark download has to present, and the last word on it.
 *
 * A CDN-hosted quark link answers HTTP 412 to any request that does not look
 * like the browser download it was minted for, so every quark download carries
 * the client UA, a pan.quark.cn Referer and this cookie. The caller that owns
 * the session (the quark layer) sets it after each batch of links, because
 * quark renews the cookie on exactly that call and the CDN wants the newest
 * value; NULL clears it on logout.
 *
 * The copy is taken here rather than borrowed so the queue never reads a
 * session the API thread is rewriting. */
void dl_set_cookie(const char *cookie);

/* Publishes the baidu session, which is a different header block on purpose: a
 * baidu CDN request carries the cookie and a netdisk UA and nothing else, while
 * a quark one adds a pan.quark.cn Referer. Kept as its own entry point rather
 * than a source parameter on dl_set_cookie so the two logins cannot be merged
 * by a careless call. NULL clears it on logout. */
void dl_set_baidu_cookie(const char *cookie);

/* Puts a finished task back in the queue. id < 0 retries every finished task.
 * Returns the number of tasks queued. */
int dl_retry(int id);

/* id < 0 means "every task in `src`" (DL_SRC_ALL covers both halves). The bulk
 * form takes a source because each page has its own 全部暂停 button: freezing a
 * 40-file drive batch by pressing it on the direct-link page would be a bug the
 * user never asked for. A paused task keeps its .part file; dl_resume puts it
 * back in the queue. Returns the number touched.
 *
 * Without an id the caller wanted a bulk action and forgot to say so - that is
 * an error at the API layer, not an instruction to touch the whole queue. */
int dl_pause(int id, int src);
int dl_resume(int id, int src);

/* id < 0 cancels everything in `src` that is still live (queued, running or
 * paused). Unlike pause, cancel also removes the task's .part file, so an
 * unfinished download is actually gone, not silently kept. Finished tasks are
 * left alone - "cancel everything" must not relabel yesterday's downloads.
 * Returns the number of tasks touched. */
int dl_cancel(int id, int src);

/* Which half of the queue a task belongs to: a file picked from the drive is
 * queued by fid, a pasted link has no fid. Both live in the same queue and the
 * same downloads.txt, so the two pages filter this field instead of the engine
 * keeping two sets of tasks. */
#define DL_SRC_ALL   0
#define DL_SRC_DRIVE 1
#define DL_SRC_LINK  2
/* A file picked from the baidu pane. Its id is a baidu fs_id, a numeric string
 * indistinguishable from a quark fid, so "fid is non-empty" stopped being a way
 * to tell the two apart: the source is stored on the task instead. Everything
 * else - the file layout, the .part resume, the speed sampling - is shared. */
#define DL_SRC_BAIDU 3

/* Concurrent download limit, one budget per source. Two counters rather than
 * one shared: a 40-file drive batch used to fill every slot, so a link the user
 * pasted and wanted immediately sat at zero behind files they had queued for
 * later. dl_set_limit clamps to [1, 8] and persists the choice. */
int dl_limit(int src);
int dl_set_limit(int src, int n);

/* Removes finished tasks from the list, restricted to `src` (DL_SRC_ALL drops
 * every source). Returns how many were dropped. */
int dl_clear_finished(int src);

/* How many are downloading right now. DL_SRC_ALL counts both sources. */
int dl_running(int src);
int dl_count(void);

/* JSON snapshot. Returns 0, or -1 when the buffer is too small. */
int dl_json(char *out, size_t cap);

/* Basename of a URL, sanitised for use as a file name. Always non-empty. */
void dl_guess_name(const char *url, char *out, size_t cap);

void dl_shutdown(void);

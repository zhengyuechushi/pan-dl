/* See boot.h for why this exists.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 3, or (at your option) any
 * later version.
 */

#include "boot.h"
#include "build.h"

#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <stdlib.h>

#define BOOT_DIR_MAX 280

/* How the file is kept: one file, split into one section per start, and only
 * the newest few sections survive. The old rule rotated at 120 KB into a second
 * file and never deleted anything, so boot.log grew for months and the bit
 * worth reading was buried under it. A "section" is exactly what a user means
 * by "这次加载" - the header line is written once per boot, below. */
#define BOOT_KEEP_SESSIONS 4
#define BOOT_HEAD "===== 启动 "
#define BOOT_TRACK 8             /* newest section starts kept while cutting */
#define BOOT_READ_MAX (512 * 1024) /* tail read; older bytes are dropped */
#define BOOT_STAMP_MAX 32

static void
boot_dir(char *out, size_t cap) {
#ifdef __SCE__
  snprintf(out, cap, "/data/pan-dl");
#else
  const char *env = getenv("QDL_DATA_DIR");

  /* Same directory as api.c's data_dir(): the log belongs next to the queue and
   * the cookie, so one folder is all a reset has to delete. */
  snprintf(out, cap, "%s", (env && *env) ? env : "./.pan-dl-data");
#endif
}

/* Moves one directory out of the way of a rename, once.
 *
 * Same filesystem, so rename() is atomic and costs nothing; a target that
 * already exists means someone has been here before (or a downgrade ran), and
 * in that case both are left exactly as they are. */
static int
boot_move_dir(const char *from, const char *to) {
  struct stat st;

  if(stat(from, &st) != 0 || !S_ISDIR(st.st_mode)) {
    return 0;
  }
  if(stat(to, &st) == 0) {
    return 0;
  }
  return rename(from, to) == 0;
}

void
boot_migrate_data_dir(void) {
#ifdef __SCE__
  /* 0.13 renamed the product, and the data directory with it. /data/quark-dl
   * held the queue, the settings and both login cookies - leaving it behind
   * would log every existing user out on upgrade, and a cookie is exactly the
   * thing nobody wants to paste twice. */
  if(boot_move_dir("/data/quark-dl", "/data/pan-dl")) {
    boot_trace("数据目录迁移 /data/quark-dl -> /data/pan-dl");
  }
#else
  /* The host build keeps its state next to the binary and CI points
   * QDL_DATA_DIR at a temp directory, so there is nothing to migrate there.
   * Doing it anyway keeps a developer's local run from losing its queue. */
  if(!getenv("QDL_DATA_DIR") && boot_move_dir("./.quark-dl-data", "./.pan-dl-data")) {
    boot_trace("数据目录迁移 ./.quark-dl-data -> ./.pan-dl-data");
  }
#endif
}

/* Opened, written and closed per line. A buffered stream would lose the last
 * line before a crash, which is the one that says where it died. */
static int
boot_open(void) {
  char dir[BOOT_DIR_MAX];
  char path[BOOT_DIR_MAX + 16];
  int fd;

  boot_dir(dir, sizeof(dir));
  snprintf(path, sizeof(path), "%s/boot.log", dir);

  fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
  if(fd >= 0) {
    return fd;
  }
  /* First run on a clean console: the directory is made by dl_init, which has
   * not run yet when the first line is written. */
  mkdir(dir, 0755);
  return open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
}

/* Last stamp written, kept for the crash handler. localtime_r is not safe to
 * call from a signal handler (it may take a lock and read the timezone file),
 * and a crash handler that blocks is worse than a line with a stale second in
 * it. The line before a crash is written by boot_trace, so this is within a
 * second of the crash anyway. */
static char boot_last_stamp[BOOT_STAMP_MAX];

/* Readable time on every line. The bare epoch it used to carry was correct but
 * unreadable: "1797269160" takes a converter before it says 02:16. Seconds are
 * enough - the file is append-only, so order is never in question. */
static void
boot_stamp(char *out, size_t cap) {
  time_t now = time(0);
  struct tm tm;
  size_t n;

  if(cap == 0) {
    return;
  }
  memset(&tm, 0, sizeof(tm));
  if(!localtime_r(&now, &tm) || strftime(boot_last_stamp, sizeof(boot_last_stamp),
                                         "%Y-%m-%d %H:%M:%S", &tm) == 0) {
    snprintf(boot_last_stamp, sizeof(boot_last_stamp), "%ld", (long)now);
  }
  n = strlen(boot_last_stamp);
  if(n >= cap) {
    n = cap - 1;
  }
  memcpy(out, boot_last_stamp, n);
  out[n] = 0;
}

void
boot_trace(const char *fmt, ...) {
  char msg[280];
  char line[420];
  char stamp[BOOT_STAMP_MAX];
  va_list ap;
  int n;
  int fd;

  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);

  boot_stamp(stamp, sizeof(stamp));
  n = snprintf(line, sizeof(line), "[%s] %s\n", stamp, msg);
  if(n <= 0) {
    return;
  }
  if(n > (int)sizeof(line) - 1) {
    n = (int)sizeof(line) - 1;
  }

  fd = boot_open();
  if(fd < 0) {
    return;
  }
  if(write(fd, line, (size_t)n) < 0) {
    /* Nothing useful to do: the whole point of this file is that it is the last
     * resort, and it must never be the reason the payload stops. */
  }
  close(fd);
}

/* Reads at most `max` bytes from the tail of `path`, NUL terminated. A file cut
 * in the middle of a line leaves a partial first line, which the section scan
 * below simply does not recognise - it is dropped with the older bytes. */
static char *
boot_tail(const char *path, size_t max, size_t *len) {
  FILE *f;
  long sz;
  size_t want;
  char *buf;

  *len = 0;
  f = fopen(path, "rb");
  if(!f) {
    return NULL;
  }
  if(fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) < 0) {
    fclose(f);
    return NULL;
  }
  want = (size_t)sz < max ? (size_t)sz : max;
  buf = (char *)malloc(want + 1);
  if(!buf) {
    fclose(f);
    return NULL;
  }
  if(want > 0 && fseek(f, sz - (long)want, SEEK_SET) != 0) {
    free(buf);
    fclose(f);
    return NULL;
  }
  *len = fread(buf, 1, want, f);
  buf[*len] = 0;
  fclose(f);
  return buf;
}

/* A section header only counts at the start of a line, otherwise a log line
 * that happens to quote this text would cut the file in the wrong place. */
static int
boot_is_head(const char *buf, size_t len, size_t at) {
  return (at == 0 || buf[at - 1] == '\n') &&
         (len - at) >= sizeof(BOOT_HEAD) - 1 &&
         memcmp(buf + at, BOOT_HEAD, sizeof(BOOT_HEAD) - 1) == 0;
}

static int
boot_has_head(const char *buf, size_t len) {
  size_t off = 0;

  while(off < len) {
    const char *nl;

    if(boot_is_head(buf, len, off)) {
      return 1;
    }
    nl = (const char *)memchr(buf + off, '\n', len - off);
    if(!nl) {
      break;
    }
    off = (size_t)(nl - buf) + 1;
  }
  return 0;
}

/* boot.log plus whatever is left of a pre-0.13.5 boot.log.old, in one buffer.
 * The merge exists so an upgrade does not throw away the run that just failed:
 * the old two-generation pair is folded into the new single file exactly once,
 * and the .old file is unlinked afterwards.
 *
 * Neither file was written with section headers before this build, and the cut
 * is made at headers - so a headerless block gets one here. Without it the
 * upgrade would "merge" the old generation and then immediately cut it away,
 * which looks exactly like losing the log the user was asked to report. */
static char *
boot_history(const char *path, const char *old, size_t *len) {
  static const char head_old[] =
      "\n===== 启动 （更早的日志，没有分段头） =====\n";
  static const char head_new[] =
      "\n===== 启动 （上一次加载，没有分段头） =====\n";
  size_t a = 0;
  size_t b = 0;
  char *oa = boot_tail(old, BOOT_READ_MAX / 2, &a);
  char *nb = boot_tail(path, BOOT_READ_MAX / 2, &b);
  size_t pa = (a > 0 && !boot_has_head(oa, a)) ? sizeof(head_old) - 1 : 0;
  size_t pb = (b > 0 && !boot_has_head(nb, b)) ? sizeof(head_new) - 1 : 0;
  char *all;
  size_t at = 0;

  *len = 0;
  if(!oa && !nb) {
    return NULL;
  }
  all = (char *)malloc(pa + a + pb + b + 1);
  if(!all) {
    free(oa);
    free(nb);
    return NULL;
  }
  if(pa > 0) {
    memcpy(all, head_old, pa);
    at += pa;
  }
  if(a > 0) {
    memcpy(all + at, oa, a);
    at += a;
  }
  if(pb > 0) {
    memcpy(all + at, head_new, pb);
    at += pb;
  }
  if(b > 0) {
    memcpy(all + at, nb, b);
    at += b;
  }
  all[at] = 0;
  *len = at;
  free(oa);
  free(nb);
  return all;
}

/* Called once from main, before the first line is written.
 *
 * Rewrites the file as: the newest (BOOT_KEEP_SESSIONS - 1) old sections, then
 * a header for this run. Writing through a temporary and renaming keeps a power
 * loss in the middle of the rewrite from reducing the log to nothing - the
 * previous file stays intact until the new one is complete.
 *
 * Failure is never fatal: if anything here goes wrong the old file is left
 * alone and boot_trace appends to it as before. A log that is too long is a
 * nuisance; a payload that will not start because of its log is a bug. */
void
boot_reset(void) {
  char dir[BOOT_DIR_MAX];
  char path[BOOT_DIR_MAX + 16];
  char old[BOOT_DIR_MAX + 24];
  char tmp[BOOT_DIR_MAX + 24];
  char stamp[BOOT_STAMP_MAX];
  char *buf;
  size_t len = 0;
  size_t keep = 0;
  size_t off;
  long marks[BOOT_TRACK];
  int nmark = 0;
  int dropped = 0;
  FILE *f;
  static int done = 0;

  /* Two callers: the asset constructor (so this run's first line is its own
   * header rather than a tail on the previous one) and main. The first one
   * wins; the second is a no-op instead of opening a second empty section. */
  if(done) {
    return;
  }
  done = 1;

  boot_dir(dir, sizeof(dir));
  /* The constructor can run before anything has created the data directory -
   * boot_open would make it, but the rewrite below needs it to exist first. */
  (void)mkdir(dir, 0755);
  snprintf(path, sizeof(path), "%s/boot.log", dir);
  snprintf(old, sizeof(old), "%s/boot.log.old", dir);

  buf = boot_history(path, old, &len);
  if(!buf) {
    /* Nothing to cut. The header below is still worth writing: it is what makes
     * "本次加载" visible in the tab after the very first start. */
    buf = (char *)malloc(1);
    if(!buf) {
      return;
    }
    buf[0] = 0;
    len = 0;
  }

  for(off = 0; off < len; ) {
    const char *nl;

    if(boot_is_head(buf, len, off)) {
      if(nmark == BOOT_TRACK) {
        memmove(marks, marks + 1, sizeof(marks[0]) * (BOOT_TRACK - 1));
        nmark--;
      }
      marks[nmark++] = (long)off;
    }
    nl = (const char *)memchr(buf + off, '\n', len - off);
    if(!nl) {
      break;
    }
    off = (size_t)(nl - buf) + 1;
  }

  /* This run has not written its header yet, so the newest KEEP-1 old sections
   * are what has to stay. With fewer than that, everything from the first
   * recognised header onwards is kept - anything above it belongs to a build
   * that wrote no headers, and has already been outlived. */
  if(nmark >= BOOT_KEEP_SESSIONS) {
    keep = (size_t)marks[nmark - (BOOT_KEEP_SESSIONS - 1)];
  } else if(nmark > 0) {
    keep = (size_t)marks[0];
  }
  dropped = keep > 0;

  snprintf(tmp, sizeof(tmp), "%s/boot.log.tmp", dir);
  f = fopen(tmp, "wb");
  if(!f) {
    free(buf);
    return;
  }
  if(keep < len) {
    if(fwrite(buf + keep, 1, len - keep, f) != len - keep) {
      fclose(f);
      unlink(tmp);
      free(buf);
      return;
    }
    /* A tail cut in the middle of a line leaves no newline; the header below
     * has to start on its own line even then. */
    if(buf[len - 1] != '\n') {
      (void)fputc('\n', f);
    }
  }
  boot_stamp(stamp, sizeof(stamp));
  fprintf(f, "%s%s · %s %s · pid %d =====\n", BOOT_HEAD, stamp, APP_NAME,
          APP_VERSION, (int)getpid());
  (void)fflush(f);
  (void)fsync(fileno(f));
  fclose(f);

  if(rename(tmp, path) != 0) {
    unlink(tmp);
    free(buf);
    return;
  }
  /* Folded into boot.log above; a leftover generation would just grow again. */
  unlink(old);
  free(buf);

  if(dropped) {
    boot_trace("日志：只保留最近 %d 次启动的记录", BOOT_KEEP_SESSIONS);
  }
}

static const char *
boot_signal_name(int sig) {
  switch(sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGBUS:  return "SIGBUS";
    case SIGILL:  return "SIGILL";
    case SIGABRT: return "SIGABRT";
    case SIGFPE:  return "SIGFPE";
    default:      return "signal";
  }
}

static void
boot_on_crash(int sig) {
  const char *name = boot_signal_name(sig);
  int fd;

  /* Written with plain write() and a fixed string: a crash handler that calls
   * printf can crash on the way to reporting a crash. */
  fd = boot_open();
  if(fd >= 0) {
    static const char pre[] = "FATAL [";
    static const char mid[] = "] ";
    static const char post[] = " — the line above is where it stopped\n";

    (void)!write(fd, pre, sizeof(pre) - 1);
    (void)!write(fd, boot_last_stamp, strlen(boot_last_stamp));
    (void)!write(fd, mid, sizeof(mid) - 1);
    (void)!write(fd, name, strlen(name));
    (void)!write(fd, post, sizeof(post) - 1);
    close(fd);
  }
  /* Take the default action, so the console sees a crash rather than a process
   * that quietly decided to exit. */
  signal(sig, SIG_DFL);
  raise(sig);
}

void
boot_watch_signals(void) {
  static const int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE};
  struct sigaction sa;

  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = boot_on_crash;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_RESETHAND;
  for(size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
    sigaction(sigs[i], &sa, 0);
  }
}

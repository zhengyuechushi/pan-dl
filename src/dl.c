/* The download queue.
 *
 * Shape of a task on disk: "<dir>/<name>.part" while bytes are still arriving,
 * then a rename to "<dir>/<name>". The rename is the only moment a file becomes
 * "done", so a half-written download can never be mistaken for a complete one,
 * and .part is exactly what a retry resumes from.
 *
 * Retries are per task and capped, because the interesting failures on a
 * console are (a) the link expired, which no amount of retrying fixes, and
 * (b) the connection died mid-file, which one retry fixes. Both are reported
 * with the HTTP status so the answer is visible in the UI instead of inferred
 * from a truncated file. */

#include "dl.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/vfs.h>
#else
#include <sys/mount.h>
#endif

#include "boot.h"
#include "baidu.h"
#include "httpc.h"
#include "quark.h"

typedef struct {
  int id; /* 0 means the slot is free */
  /* Which surface queued it: DL_SRC_DRIVE, DL_SRC_LINK or DL_SRC_BAIDU. Stored
   * rather than inferred, because a baidu fs_id is a numeric string exactly
   * like a quark fid. 0 means "written by a version that did not record it",
   * and task_src() falls back to the old inference for those. */
  int src;
  int state;
  int attempts;
  volatile int cancel;
  volatile int pause;
  long long done;
  long long total;
  /* Speed sampling: the worker records how many bytes it has written and when,
   * and dl_json turns the delta into bytes/second. A task that is not running
   * reports 0. */
  long long sample_done;
  long long sample_ms;
  char url[QUARK_URL_MAX];
  /* A quark file is queued by its fid, not by a pre-signed direct link: the
   * link is minted when the download actually starts, so a file that waits in
   * the queue behind several 4 GB downloads is not handed an already-expired
   * signature. Empty for a plain URL pasted into /api/dl/add. */
  char fid[QUARK_FID_MAX];
  /* The identity a baidu file is queued by, and the reason this field exists
   * instead of reusing fid: a baidu download is minted from a *path*
   * ("/我的视频/xxx.mp4"), which is far longer than 48 bytes, and an fs_id -
   * the other candidate - is a numeric string that would be read back as a
   * quark fid. Kept next to fid rather than behind a union so a task whose
   * source is rewritten in place cannot inherit the other drive's identity. */
  char srcpath[BD_PATH_MAX];
  char dir[300];
  /* A name can now be a relative path ("剧集/第01话.mkv") so the download
   * recreates the folder tree it came from, not a bare file name. */
  char name[512];
  char err[140];
} dl_task;

static dl_task g_task[DL_MAX];
static int g_count;
/* One budget per source, indexed by task_src() - 1: [0] a file picked from the
 * drive, [1] a pasted link, [2] a baidu file. Named rather than a bare 3
 * because the third one arrived a version later, and every place that still
 * said "2" kept compiling - including one that decided whether a finished
 * download gives its slot back. */
#define DL_SRC_SLOTS 3

static int g_running[DL_SRC_SLOTS];
static int g_limit[DL_SRC_SLOTS] = {DL_DEFAULT_LIMIT, DL_DEFAULT_LIMIT,
                                    DL_DEFAULT_LIMIT_BD};
static int g_next_id = 1;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
/* Guards settings.txt only. save_settings is called from dl_set_default_dir and
 * dl_set_limit while they hold g_lock, so it cannot reuse g_lock without
 * deadlocking. Two locks, always taken in this order (queue first, then file),
 * is what keeps a settings write out of a download's way. */
static pthread_mutex_t g_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_data[300] = "/data/pan-dl";
static char g_dir[300] = DL_DEFAULT_DIR;

/* "Referer: ...\r\nCookie: ...\r\n" for quark downloads, empty when nobody has
 * logged in. Written by the API thread, read by the download threads, hence the
 * queue's lock; a whole session is ~300 bytes in practice, so the copy that a
 * task takes is cheap next to the file it is about to fetch. */
static char g_hdr[QUARK_COOKIE_MAX + 96];

/* "Cookie: ...\r\n" for baidu downloads, and nothing else. No Referer: a baidu
 * CDN link is minted per file and does not repeat the browser's anti-hotlink
 * check, but it does insist on the netdisk UA. Kept separate from g_hdr so a
 * quark session can never be sent to a baidu host or the other way round. */
static char g_hdr_bd[QUARK_COOKIE_MAX + 96];

/* Set once the classic PCS endpoint has worked for a baidu file. Some networks
 * get 403 31362 "sign error" on every /api/filemetas dlink, and probing the
 * signed link first on each retry only wastes a request (and a fresh link);
 * with this set the worker goes straight to the channel that answered. Cleared
 * again if the classic channel is refused, so the fallback is not one-way. */
static int g_bd_classic;

/* How many fresh baidu links one dl_attempt mints when a segmented range is
 * refused with 403/412 before giving up on four connections for this attempt.
 * The worker still has its own 6-attempt budget on top. */
#define BD_SEG_REFRESH 3

static void pump_locked(void);
static void save_locked(void);
static int task_src(const dl_task *t);
static const char *task_ua(const dl_task *t);
static void hdr_snapshot_for(const dl_task *t, char *out, size_t cap);
/* Reads the business code out of a refusal body; defined with the probe it
 * belongs to, used by every path that has to explain a 4xx. */
static int refusal_code(const char *body);

/* ---------------------------------------------------------------- helpers */

/* Monotonic milliseconds, used to turn a byte delta into a speed. */
static long long
now_ms(void) {
  struct timespec ts;

  if(clock_gettime(CLOCK_MONOTONIC, &ts)) {
    return 0;
  }
  return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int
app(char *buf, size_t cap, size_t *used, const char *fmt, ...) {
  va_list ap;
  int n;

  if(*used >= cap) {
    return -1;
  }
  va_start(ap, fmt);
  n = vsnprintf(buf + *used, cap - *used, fmt, ap);
  va_end(ap);
  if(n < 0 || (size_t)n >= cap - *used) {
    return -1;
  }
  *used += (size_t)n;
  return 0;
}

static int
jstr(char *buf, size_t cap, size_t *used, const char *s) {
  if(app(buf, cap, used, "\"") < 0) {
    return -1;
  }
  for(; s && *s; s++) {
    unsigned char c = (unsigned char)*s;

    if(c == '"' || c == '\\') {
      if(app(buf, cap, used, "\\%c", c) < 0) {
        return -1;
      }
    } else if(c < 0x20) {
      if(app(buf, cap, used, " ") < 0) {
        return -1;
      }
    } else if(app(buf, cap, used, "%c", c) < 0) {
      return -1;
    }
  }
  return app(buf, cap, used, "\"");
}

static int
mkdirs(const char *path) {
  /* Sized for a download directory (300) plus a nested relative path (512). */
  char tmp[1024];
  size_t i;
  size_t n;

  n = strlen(path);
  if(n == 0 || n >= sizeof(tmp)) {
    return -1;
  }
  memcpy(tmp, path, n + 1);
  for(i = 1; i <= n; i++) {
    char sep;

    if(i < n && tmp[i] != '/') {
      continue;
    }
    sep = tmp[i];
    tmp[i] = 0;
    if(mkdir(tmp, 0777) == 0) {
      /* mkdir's mode is filtered through the umask, and a 0755 directory is
       * exactly what makes an FTP client (or any other tool on the console)
       * unable to write into the folder we just created for it. Every other
       * entry under /data/homebrew is 0777, so match that instead of relying
       * on the umask. */
      chmod(tmp, 0777);
    } else if(errno != EEXIST) {
      tmp[i] = sep;
      return -1;
    }
    tmp[i] = sep;
  }
  return 0;
}

static long long
disk_free(const char *dir) {
  struct statfs sfs;

  if(statfs(dir, &sfs) != 0) {
    return -1;
  }
  return (long long)sfs.f_bavail * (long long)sfs.f_bsize;
}

static int
path_join(char *out, size_t cap, const char *dir, const char *name,
          const char *suffix) {
  int n = snprintf(out, cap, "%s/%s%s", dir, name, suffix ? suffix : "");

  return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

/* Can a download actually be written into this directory?
 *
 * Not `access(dir, W_OK)`. On this console's /data mount that call answers
 * EACCES for directories that open(O_CREAT) writes into perfectly well - the
 * user sees "目录不可写" on a folder they are downloading into at the same
 * moment. The only honest test is the thing a download does anyway: create a
 * file, then remove it. `why` receives the errno that stopped us, so the
 * message names the real reason (read-only mount, no permission) instead of
 * blaming the path. */
static int
dir_writable(const char *dir, int *why) {
  static const char *const names[] = {".qdl-wtest", ".qdl-wtest-2"};
  char path[1024];
  size_t i;

  for(i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    int fd;

    if(path_join(path, sizeof(path), dir, names[i], "") != 0) {
      *why = ENAMETOOLONG;
      return -1;
    }
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if(fd >= 0) {
      close(fd);
      unlink(path);
      return 0;
    }
    if(errno != EEXIST) {
      *why = errno;
      return -1;
    }
  }
  /* Both probe names were taken: this directory is not ours to write in. */
  *why = EACCES;
  return -1;
}

/* A link is not a public file: the CDN behind it repeats the anti-hotlink
 * checks of the browser download it was minted for, and answers HTTP 412 to a
 * request that carries none of them. Hence the client UA, a pan.quark.cn
 * Referer and the session cookie on every quark download.
 *
 * The cookie is a login, so it only travels to quark's own hosts and to this
 * machine. /api/dl/add accepts a URL from anyone who can reach the port, and an
 * unconditional header would turn that into a way to read the session off your
 * own server. Loopback is trusted because that is where the download tests
 * point their mock server. */
static int
quark_host(const char *url) {
  int tls = 0;
  unsigned short port = 0;
  char host[200];
  /* Only the host is read here, but the parse still has to walk the whole URL,
   * so the buffer must be able to take the whole query: a link too long for it
   * would otherwise be mistaken for "not a quark host" and the download would
   * go out with no cookie at all. */
  char path[QUARK_URL_MAX];

  if(!url ||
     http_url_parse(url, &tls, host, sizeof(host), &port, path, sizeof(path))) {
    return 0;
  }
  if(strstr(host, "quark")) {
    return 1;
  }
  return !strcmp(host, "127.0.0.1") || !strcmp(host, "localhost") ||
         !strcmp(host, "::1");
}

/* The header block the API thread last published, copied under the lock so a
 * download that takes a minute never holds it. Which block depends on where the
 * task came from: a baidu download presents its own session and nothing else,
 * and everything else presents the quark one. */
static void
hdr_snapshot_for(const dl_task *t, char *out, size_t cap) {
  pthread_mutex_lock(&g_lock);
  snprintf(out, cap, "%s", task_src(t) == DL_SRC_BAIDU ? g_hdr_bd : g_hdr);
  pthread_mutex_unlock(&g_lock);
}

/* Cleans a file name, and now a relative path too. A quark folder can hand the
 * queue a name like "剧集/第01话.mkv": the '/' is a real separator that must
 * survive so the download recreates the folder tree on disk, not a character to
 * mangle. So each segment is cleaned on its own, slashes are kept, and the two
 * things that would let a name escape the download directory are stripped:
 * a leading '/' (absolute path) and any ".." segment (parent traversal). */
static void
sanitize_name(const char *in, char *out, size_t cap) {
  size_t o = 0;
  int seg_start = 1; /* beginning of a segment: nothing written for it yet */

  for(; in && *in && o + 1 < cap; in++) {
    unsigned char c = (unsigned char)*in;

    if(c == '/') {
      /* Collapse runs and drop a trailing slash; a lone '/' becomes a segment
       * boundary, never a path that starts at the filesystem root. */
      if(o && out[o - 1] != '/') {
        out[o++] = '/';
      }
      seg_start = 1;
      continue;
    }
    if((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
       (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_' ||
       c == '(' || c == ')' || c == ' ' || c >= 0x80) {
      if(seg_start && (c == ' ' || c == '.')) {
        /* A segment must not begin with a space or a dot: a dot-prefixed name
         * is how "." and ".." hide, and a leading space is what trips up a
         * rename later. Skip it. */
        continue;
      }
      out[o++] = (char)c;
      seg_start = 0;
    } else {
      if(seg_start) {
        /* Drop a character that would only pad the front of a segment. */
        continue;
      }
      out[o++] = '_';
    }
  }
  /* Trim spaces/dots off the very end, then collapse any trailing slash so the
   * name never ends with one. */
  while(o && (out[o - 1] == ' ' || out[o - 1] == '.')) {
    o--;
  }
  while(o > 1 && out[o - 1] == '/') {
    o--;
  }
  out[o] = 0;

  /* A ".." segment anywhere in the path would climb out of the download
   * directory, and "." is a no-op segment. Replace each with "_" in place. */
  {
    char *seg = out;
    for(;;) {
      char *slash = strchr(seg, '/');
      size_t seglen = slash ? (size_t)(slash - seg) : strlen(seg);

      if((seglen == 2 && seg[0] == '.' && seg[1] == '.') ||
         (seglen == 1 && seg[0] == '.')) {
        memset(seg, '_', seglen);
      }
      if(!slash) {
        break;
      }
      seg = slash + 1;
    }
  }

  if(!o || !strcmp(out, ".") || !strcmp(out, "..")) {
    snprintf(out, cap, "download.bin");
  }
}

void
dl_guess_name(const char *url, char *out, size_t cap) {
  const char *p;
  const char *seg;
  const char *end;
  char raw[220];
  size_t n;

  out[0] = 0;
  if(!url) {
    snprintf(out, cap, "download.bin");
    return;
  }
  /* The last segment of the path, before '?' or '#'. Not the whole path: a name
   * is allowed to carry '/' (that is how a folder from the drive becomes a
   * folder on disk), so taking everything after the first slash turned a link
   * like https://host/downloads/apps/desktop/x.zip into a file tree under the
   * download directory instead of a file called x.zip. A pasted link is one
   * file, so only its last segment is the name. */
  p = strstr(url, "://");
  p = p ? p + 3 : url;
  p = strchr(p, '/');
  if(!p) {
    snprintf(out, cap, "download.bin");
    return;
  }
  end = p + strcspn(p, "?#");
  seg = p;
  while(p < end) {
    if(*p == '/') {
      seg = p + 1;
    }
    p++;
  }
  if(seg >= end) {
    snprintf(out, cap, "download.bin");
    return;
  }
  n = (size_t)(end - seg);
  if(n >= sizeof(raw)) {
    n = sizeof(raw) - 1;
  }
  memcpy(raw, seg, n);
  raw[n] = 0;
  sanitize_name(raw, out, cap);
}

/* ------------------------------------------------------------ persistence */

static void
save_locked(void) {
  char path[400];
  char tmp[410];
  FILE *f;
  int i;

  snprintf(tmp, sizeof(tmp), "%s/downloads.txt.tmp", g_data);
  snprintf(path, sizeof(path), "%s/downloads.txt", g_data);
  f = fopen(tmp, "w");
  if(!f) {
    return;
  }
  for(i = 0; i < g_count; i++) {
    dl_task *t = &g_task[i];
    int state;

    if(!t->id) {
      continue;
    }
    /* A task interrupted by a crash comes back as queued, never as running:
     * nothing is downloading it once the process is gone. */
    state = (t->state == DL_RUNNING) ? DL_QUEUED : t->state;
    /* Ten fields as of 0.13: id,state,done,total,dir,name,fid,url,src,srcpath.
     * The versioned ones go last so a file written by an older version - nine,
     * eight or seven fields - still parses: the loader treats a missing tenth
     * field as "no path", which is exactly what those versions meant. */
    fprintf(f, "%d|%d|%lld|%lld|%s|%s|%s|%s|%d|%s\n", t->id, state, t->done,
            t->total, t->dir, t->name, t->fid, t->url, task_src(t), t->srcpath);
  }
  if(fclose(f) == 0) {
    rename(tmp, path);
  }
}

/* Clamps and stores a limit without pumping or saving: load_settings runs
 * before the queue is usable, and there is nothing to start yet. */
static void
set_limit_value(int slot, int n) {
  if(n < 1) {
    n = 1;
  }
  if(n > 8) {
    n = 8;
  }
  g_limit[slot] = n;
}

static void
load_settings(void) {
  char path[400];
  char line[400];
  FILE *f;

  snprintf(path, sizeof(path), "%s/settings.txt", g_data);
  f = fopen(path, "r");
  if(!f) {
    return;
  }
  while(fgets(line, sizeof(line), f)) {
    char *v;

    line[strcspn(line, "\r\n")] = 0;
    if(!strncmp(line, "dir=", 4) && line[4] == '/') {
      v = line + 4;
      /* A settings file from 0.12.1 or earlier carries the old default, which
       * dumped films straight into the directory that holds the payloads.
       * Only that exact value is rewritten - a path the user picked is theirs. */
      if(!strcmp(v, DL_LEGACY_DIR) || !strcmp(v, DL_PREV_DIR)) {
        v = DL_DEFAULT_DIR;
      }
      snprintf(g_dir, sizeof(g_dir), "%s", v);
    } else if(!strncmp(line, "limit_drive=", 12)) {
      set_limit_value(0, atoi(line + 12));
    } else if(!strncmp(line, "limit_link=", 11)) {
      set_limit_value(1, atoi(line + 11));
    } else if(!strncmp(line, "limit_baidu=", 12)) {
      /* Absent in a settings file from before this version, which leaves the
       * baidu default of one in place - the right answer for an account that
       * has never been used from here. */
      set_limit_value(2, atoi(line + 12));
    }
  }
  fclose(f);
}

static void
save_settings(void) {
  char path[400];
  char tmp[420];
  FILE *f;

  /* Nothing here takes g_lock: dl_set_default_dir and dl_set_limit both call
   * this while already holding it, so re-acquiring would deadlock. g_limit and
   * g_dir are read as they are - each is a single int or a 300-byte string
   * written under g_lock, and a snapshot taken a moment late is still a setting
   * the user chose. */
  pthread_mutex_lock(&g_cfg_lock);
  snprintf(path, sizeof(path), "%s/settings.txt", g_data);
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  f = fopen(tmp, "w");
  if(!f) {
    pthread_mutex_unlock(&g_cfg_lock);
    return;
  }
  fprintf(f, "dir=%s\nlimit_drive=%d\nlimit_link=%d\nlimit_baidu=%d\n", g_dir,
          g_limit[0], g_limit[1], g_limit[2]);
  if(fclose(f) == 0) {
    rename(tmp, path);
  }
  pthread_mutex_unlock(&g_cfg_lock);
}

static void
load_queue(void) {
  char path[400];
  /* id|state|done|total|dir|name|fid|url. The url is the long field and the
   * last one, and the line has to hold it whole: a link read back short is a
   * broken signature that only shows up on the first attempt after a restart.
   * A queue written by an older build has no fid field (7 fields), which still
   * loads: those tasks carry a pre-signed url and no fid, so they download
   * straight from the stored link. */
  char line[QUARK_URL_MAX + 700];
  FILE *f;

  snprintf(path, sizeof(path), "%s/downloads.txt", g_data);
  f = fopen(path, "r");
  if(!f) {
    return;
  }
  while(fgets(line, sizeof(line), f) && g_count < DL_MAX) {
    /* Ten slots for ten fields: id,state,done,total,dir,name,fid,url,src,path.
     * The last one takes the remainder of the line, so a file name holding a
     * '|' survives instead of being cut at it. */
    char *field[10];
    char *p = line;
    int nfields = 0;
    dl_task *t;

    line[strcspn(line, "\r\n")] = 0;
    /* Split on '|'. Field 7 is the url and may be empty for a queued task whose
     * link is minted at download time; field 8, the source, and field 9, the
     * baidu path, only exist in files this version writes. */
    field[0] = p;
    nfields = 1;
    while(nfields < 10) {
      char *bar = strchr(p, '|');

      if(!bar) {
        break;
      }
      *bar = 0;
      field[nfields] = bar + 1;
      nfields++;
      p = bar + 1;
    }
    if(nfields < 7) {
      continue;
    }
    t = &g_task[g_count++];
    memset(t, 0, sizeof(*t));
    t->id = atoi(field[0]);
    t->state = atoi(field[1]);
    t->done = strtoll(field[2], NULL, 10);
    t->total = strtoll(field[3], NULL, 10);
    /* A queue written before the rename points at the old default. dl_init has
     * already renamed that folder, so the task has to follow it or its .part
     * file would look missing and the download would start over. */
    snprintf(t->dir, sizeof(t->dir), "%s",
             !strcmp(field[4], DL_PREV_DIR) ? DL_DEFAULT_DIR : field[4]);
    snprintf(t->name, sizeof(t->name), "%s", field[5]);
    if(nfields >= 8) {
      snprintf(t->fid, sizeof(t->fid), "%s", field[6]);
      snprintf(t->url, sizeof(t->url), "%s", field[7]);
    } else {
      snprintf(t->url, sizeof(t->url), "%s", field[6]);
    }
    /* A missing or nonsensical source is left at 0, which task_src() reads as
     * "work it out from the fid" - the rule every earlier version used. A value
     * outside the known range is dropped here rather than trusted, because it
     * indexes g_running[] a few lines later. */
    if(nfields >= 9) {
      int s = atoi(field[8]);

      t->src = (s >= DL_SRC_DRIVE && s <= DL_SRC_BAIDU) ? s : 0;
    }
    /* The identity a baidu task is minted from. Last field, so a name holding
     * a '|' survives instead of being cut at it. */
    if(nfields >= 10) {
      snprintf(t->srcpath, sizeof(t->srcpath), "%s", field[9]);
    }
    /* A task is not a download unless it is one of the three: a pasted URL, a
     * fid to mint from, or a baidu path to mint from. A baidu task has neither
     * of the first two - its link does not exist yet - so leaving this check
     * alone would silently drop the whole baidu queue on every restart. */
    if(!t->fid[0] && !t->srcpath[0] &&
       (!t->url[0] || strncmp(t->url, "http", 4))) {
      g_count--;
      continue;
    }
    if(t->state == DL_RUNNING || t->state == DL_CANCELED) {
      t->state = DL_QUEUED;
    }
    /* A task whose file is gone is not "done", whatever the queue file says.
     * Saying so at load time keeps the list honest, and it is what gives the
     * "重新下载" button something to mean. */
    if(t->state == DL_DONE) {
      char full[1024];
      struct stat st;

      if(path_join(full, sizeof(full), t->dir, t->name, "") != 0 ||
         stat(full, &st) != 0 || st.st_size <= 0) {
        t->state = DL_MISSING;
        t->done = 0;
      }
    }
    if(t->id >= g_next_id) {
      g_next_id = t->id + 1;
    }
  }
  fclose(f);
}

/* ------------------------------------------------------------- the worker */

typedef struct {
  int fd;
  dl_task *t;
  http_result *res;
  long long have;
  int first;
  /* The first bytes of a non-success body. Discarded either way - an error page
   * is not file content - but kept long enough to be written to boot.log,
   * because a CDN's refusal explains itself in those bytes ("hotlink denied",
   * a JSON code) and "HTTP 412" alone is a dead end. */
  char errbody[220];
  size_t errlen;
} sink_ctx;

static int
sink_write(void *ctx, const void *data, size_t len) {
  sink_ctx *s = (sink_ctx *)ctx;
  const char *p = (const char *)data;

  /* An error page is not file content. Writing it would leave "gone" or an
   * XML error document at the head of a .part file, and a later resume would
   * happily append the real bytes behind it. */
  if(s->res->status >= 300) {
    size_t room = sizeof(s->errbody) - 1 - s->errlen;

    if(room > 0) {
      size_t n = len < room ? len : room;

      memcpy(s->errbody + s->errlen, data, n);
      s->errlen += n;
      s->errbody[s->errlen] = 0;
    }
    return 0;
  }
  if(s->first) {
    s->first = 0;
    /* 200 to a ranged request means the server ignored Range. Truncating now
     * beats appending a second copy of the file onto the .part. */
    if(s->res->status == 200 && s->have > 0) {
      if(ftruncate(s->fd, 0) != 0 || lseek(s->fd, 0, SEEK_SET) < 0) {
        return -1;
      }
      s->t->done = 0;
    }
  }
  while(len) {
    ssize_t n = write(s->fd, p, len);

    if(n < 0) {
      if(errno == EINTR) {
        continue;
      }
      return -1;
    }
    p += n;
    len -= (size_t)n;
    __atomic_fetch_add(&s->t->done, (long long)n, __ATOMIC_RELAXED);
  }
  return 0;
}

/* --------------------------------------------------- segmented (multi-conn)
 *
 * A single connection is throttled by the CDN, so a big file is split into
 * fixed-size ranges and each range is fetched over its own connection, several
 * at a time, written to its offset with pwrite. This is the shape the working
 * exFAT build's native downloader uses (32 MiB ranges, 8 connections) and the
 * only thing that makes a multi-gigabyte file hit full speed on the console.
 *
 * A range is retried on its own: one slow or refused range must not tear down
 * the seven that are healthy. The whole file is pre-sized with ftruncate so the
 * holes that a yet-unwritten range leaves are bounded and the final size is
 * right; on a filesystem without sparse support that allocation is done once,
 * not per range. */

typedef struct seg_pool seg_pool;

/* Shared state, one per segmented download. */
struct seg_pool {
  pthread_mutex_t lock;
  int cancelled;        /* set when the whole file is cancelled */
  int result;           /* first non-zero worker outcome; guards new claims */
  int bd;               /* baidu task: a 403/412 range means "mint a fresh link" */
  volatile int abort;   /* set with result; stops sibling ranges' transfers */
  int next;             /* next range index to claim, guarded by lock */
  /* Which ranges of this file are really on disk.
   *
   * One bit per range, persisted next to the .part. This is the difference
   * between "resume" and "start over": ranges finish out of order, so neither
   * the file length (it is preallocated to the full size) nor the contiguous
   * prefix (range 0 can be the slowest of the eight) says what is there. The
   * map does, exactly. */
  unsigned char *bits;
  int nbits;
  int complete;         /* ranges marked done in bits */
  /* Bytes written into a range that is not finished yet, per range. The bit
   * alone says "this range is whole"; a range that was halfway through when the
   * user paused has no bit and, without this, no record either - so the next
   * attempt re-fetched it from its start. That is the other half of why 继续
   * behaved like a restart: with eight ranges in flight and 32 MiB each, a
   * short pause completed none of them, and every byte went. */
  long long *part;
  long long total;
  char mapfile[1024];
  int fd;
  dl_task *t;
  const char *ua;
  char url[QUARK_URL_MAX];
  char hdrs[QUARK_COOKIE_MAX + 96];
};


typedef struct {
  dl_task *t;          /* owning task, for done/cancel and the shared .part fd */
  int fd;              /* shared, open .part descriptor (pwrite is atomic-ish) */
  int idx;             /* which range of the file this is (0-based) */
  long long begin;     /* inclusive first byte of this range */
  long long end;       /* inclusive last byte of this range */
  long long offset;    /* next write offset within the range (== bytes written) */
  http_result res;     /* this range's response */
  int errbody_len;
  char errbody[220];
  char url[QUARK_URL_MAX];
  char hdrs[QUARK_COOKIE_MAX + 96];
  const char *ua;
  seg_pool *pool;      /* shared coordinator, for the in-flight counter */
} seg_range;

/* Sink for one range: pwrite at begin+offset. A non-success body is not file
 * content, so it is discarded (and a sliver kept for the error message), the
 * same rule the single-connection sink follows. */
static int
seg_write(void *ctx, const void *data, size_t len) {
  seg_range *r = (seg_range *)ctx;
  const char *p = (const char *)data;

  if(r->res.status >= 300) {
    size_t room = sizeof(r->errbody) - 1 - (size_t)r->errbody_len;

    if(room > 0) {
      size_t n = len < room ? len : room;

      memcpy(r->errbody + r->errbody_len, data, n);
      r->errbody_len += (int)n;
      r->errbody[r->errbody_len] = 0;
    }
    return 0;
  }
  /* 200 means the server ignored Range and sent the whole file: writing it at
   * this range's offset would corrupt every other range's bytes. Refuse it and
   * let seg_fetch turn the status into a permanent failure. */
  if(r->res.status == 200) {
    return -1;
  }
  while(len) {
    ssize_t n = pwrite(r->fd, p, len, (off_t)(r->begin + r->offset));

    if(n < 0) {
      if(errno == EINTR) {
        continue;
      }
      return -1;
    }
    p += n;
    len -= (size_t)n;
    r->offset += (long long)n;
    /* Several ranges write at once, so the shared byte counter is updated
     * atomically; a plain += would race the other range threads and the API
     * thread that samples it for the speed readout. */
    __atomic_fetch_add(&r->t->done, (long long)n, __ATOMIC_RELAXED);
  }
  return 0;
}

/* Downloads one range to completion. Returns 0 on success, -1 to retry, -2
 * cancelled, -3 permanent. The retry loop lives in the caller so a retry can
 * re-open a fresh connection and a fresh signed URL. */
static int
seg_fetch(seg_range *r) {
  http_req req;
  http_result *res = &r->res;

  memset(res, 0, sizeof(*res));
  memset(&req, 0, sizeof(req));
  req.url = r->url;
  req.range_from = r->begin + r->offset;
  req.range_end = r->end;
  req.write = seg_write;
  req.write_ctx = r;
  req.abort = &r->t->cancel;
  req.abort_group = &r->pool->abort;
  req.timeout_ms = 15000;
  if(r->ua) {
    req.user_agent = r->ua;
    if(r->hdrs[0]) {
      req.extra_headers = r->hdrs;
    }
  }
  if(http_perform(&req, res) < 0) {
    /* A 200 slipped through the sink's refusal (server ignored Range and sent
     * the whole file): that is permanent for a segmented range, not a retry. */
    if(res->status == 200) {
      return -3;
    }
    /* The pool flags abort when any sibling range failed or the user
     * cancelled; neither is worth writing over the error that caused it. */
    if(r->pool->abort || r->t->cancel) {
      return -2;
    }
    snprintf(r->t->err, sizeof(r->t->err), "%s",
             res->err[0] ? res->err : "传输失败");
    return -1;
  }
  if(res->status == 416) {
    /* This range is already complete on the server's view; nothing to fetch. */
    return 0;
  }
  if(res->status == 400 || res->status == 401 || res->status == 403 ||
     res->status == 404 || res->status == 410 || res->status == 412) {
    int code = refusal_code(r->errbody);

    /* Baidu signs each dlink separately, and its CDN answers 403/412 when the
     * signature or edge did not agree with the request. Every range of this
     * file uses the same signed link, so the answer is a fresh link (the pool
     * stops, dl_attempt mints one and resumes from the map). Only the
     * documented blacklist codes are permanent. */
    if(r->pool->bd && (res->status == 403 || res->status == 412) &&
       code != BD_CODE_BLACKLIST_A && code != BD_CODE_BLACKLIST_B) {
      if(code) {
        snprintf(r->t->err, sizeof(r->t->err),
                 "HTTP %d：百度直链拒绝（服务端 %d），换新直链续传", res->status,
                 code);
      } else {
        snprintf(r->t->err, sizeof(r->t->err),
                 "HTTP %d：百度直链拒绝，换新直链续传", res->status);
      }
      return -4;
    }
    if(res->status == 412) {
      snprintf(r->t->err, sizeof(r->t->err),
               "HTTP 412：CDN 拒绝，请回网盘页重新加入（会换新直链）");
    } else if(res->status == 403 && strstr(r->errbody, "SignatureDoesNotMatch")) {
      snprintf(r->t->err, sizeof(r->t->err),
               "HTTP 403：直链签名不匹配，请回网盘页重新加入（会换新直链）");
    } else if(code) {
      snprintf(r->t->err, sizeof(r->t->err),
               "HTTP %d：链接无效或已过期（服务端 %d）", res->status, code);
    } else {
      snprintf(r->t->err, sizeof(r->t->err), "HTTP %d：链接无效或已过期",
               res->status);
    }
    return -3;
  }
  if(res->status != 200 && res->status != 206) {
    snprintf(r->t->err, sizeof(r->t->err), "HTTP %d", res->status);
    return res->status == 412 ? -3 : -1;
  }
  /* 200 means the server ignored Range: the whole file came back, so this
   * range is a lost cause only if the server really ignored it (a single range
   * request answered 200 is the whole file, not this slice). */
  if(res->status == 200) {
    return -3;
  }
  return 0;
}

/* A fixed pool of `conns` workers (8 for quark/links, 4 for baidu). Each worker
 * claims the next unfinished range from the shared queue, fetches it, records
 * it in the map and claims again. The thread count is constant for a file of
 * any size. The previous shape spawned one thread per range and joined them
 * only at the end, so a 4 GiB file at 4 MiB ranges accumulated ~500 live
 * threads and pthread_create began failing at ~2 GiB ("无法创建分片线程"). */
typedef struct {
  seg_pool *pool;
  seg_range r;          /* this worker's current range and its response */
  pthread_t th;
  int started;
  int rc;               /* outcome of the last range: 0/-1/-2/-3 */
} seg_pool_worker;

/* ------------------------------------------------------- the range map ----
 *
 * "Which ranges are on disk" used to be answered two ways, both wrong:
 *
 *   - the .part's length (0.12.10 and earlier). It is preallocated to the whole
 *     file, so it answers "finished" from the first second on and 继续 jumped
 *     straight to 完成 on a hollow file;
 *   - the contiguous prefix (0.12.11). Ranges land out of order, so the prefix
 *     stops at the first range that has not written yet - and when that range
 *     is number zero, the answer is "nothing", every byte is thrown away and
 *     the next 继续 starts from zero. With eight connections that is not an
 *     edge case, it is the common one; it is why the same pause behaved the
 *     same way on both drives.
 *
 * A bit per range is the honest answer. It is written next to the .part, so it
 * survives a pause, a kill and a reboot, and a resume only fetches the ranges
 * that are genuinely missing. The .part stays exactly the shape 0.12.8 gave it
 * (preallocated, written in place), which is also what keeps pwrite cheap. */

static void
map_path(char *out, size_t cap, const dl_task *t) {
  if(path_join(out, cap, t->dir, t->name, ".part.map") != 0) {
    out[0] = 0;
  }
}

static void
map_save(const char *path, long long total, const unsigned char *bits,
         const long long *part, int n) {
  char tmp[1100];
  FILE *f;
  int i;

  if(!path[0]) {
    return;
  }
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  f = fopen(tmp, "w");
  if(!f) {
    return;
  }
  fprintf(f, "PanDLMAP 2\n%lld %d\n", total, n);
  for(i = 0; i < (n + 7) / 8; i++) {
    fprintf(f, "%02x", bits[i]);
  }
  fprintf(f, "\n");
  /* One offset per range: how far into it the bytes really reached. Written for
   * every range, finished or not, so the map parses as one predictable shape. */
  for(i = 0; i < n; i++) {
    fprintf(f, "%lld%s", part ? part[i] : 0LL, i + 1 < n ? " " : "\n");
  }
  /* Flushed and synced before the rename: a map that promises a range the disk
   * does not hold would make a later resume skip real bytes. */
  (void)fflush(f);
  (void)fsync(fileno(f));
  fclose(f);
  if(rename(tmp, path) != 0) {
    unlink(tmp);
  }
}

/* Number of complete ranges, or -1 when there is no map this run can trust.
 * `disk` is the .part's length as found before preallocation: a map that claims
 * bytes past it describes a file that is no longer there, and is discarded.
 * `part` receives the byte offset reached inside each unfinished range; a map
 * written before this existed (version 1) simply has none. */
static int
map_load(const char *path, long long total, long long disk,
         unsigned char *bits, long long *part, int n) {
  char line[160];
  long long mt = 0;
  int mn = 0;
  int ver = 1;
  int i;
  int complete = 0;
  int hi = -1;
  int idx = 0;
  int c;
  FILE *f;

  if(!path[0]) {
    return -1;
  }
  for(i = 0; i < n; i++) {
    part[i] = 0;
  }
  f = fopen(path, "r");
  if(!f) {
    return -1;
  }
  if(!fgets(line, sizeof(line), f) || strncmp(line, "PanDLMAP ", 9) ||
     (line[9] != '1' && line[9] != '2') || fscanf(f, "%lld %d", &mt, &mn) != 2 ||
     mt != total || mn != n) {
    fclose(f);
    return -1;
  }
  ver = line[9] - '0';
  (void)fgetc(f); /* the newline that ends the header */
  /* One line of hex, then a line of offsets. The newline has to end the first
   * one: every digit of the offsets line is also a hex digit, so a reader that
   * only stopped at EOF would fold "0 1048576 ..." into the bitmap. */
  while((c = fgetc(f)) != EOF) {
    int d;

    if(c == '\n') {
      break;
    }
    if(c >= '0' && c <= '9') {
      d = c - '0';
    } else if(c >= 'a' && c <= 'f') {
      d = c - 'a' + 10;
    } else if(c >= 'A' && c <= 'F') {
      d = c - 'A' + 10;
    } else {
      continue;
    }
    if(idx >= (n + 7) / 8) {
      /* More hex than this many ranges needs; skip the rest of the line rather
       * than letting it spill into the offsets below. */
      continue;
    }
    if(hi < 0) {
      hi = d;
    } else {
      bits[idx++] = (unsigned char)((hi << 4) | d);
      hi = -1;
    }
  }
  if(ver >= 2) {
    for(i = 0; i < n; i++) {
      long long v = 0;

      if(fscanf(f, "%lld", &v) != 1) {
        break;
      }
      if(v < 0) {
        v = 0;
      }
      if(v > SEG_BYTES) {
        v = SEG_BYTES;
      }
      part[i] = v;
    }
  }
  fclose(f);
  for(i = 0; i < n; i++) {
    if(bits[i >> 3] & (1u << (i & 7))) {
      long long e = (long long)(i + 1) * SEG_BYTES;

      if(e > total) {
        e = total;
      }
      if(e > disk) {
        memset(bits, 0, (size_t)((n + 7) / 8));
        for(idx = 0; idx < n; idx++) {
          part[idx] = 0;
        }
        return -1;
      }
      complete++;
    }
  }
  return complete;
}

/* Claims the next unfinished range for one worker. Called with pool->lock
 * held. Returns 1 when r was filled, 0 when nothing is left to fetch. */
static int
seg_claim(seg_pool *pool, seg_range *r) {
  while(pool->next < pool->nbits) {
    int next = pool->next;
    long long begin;
    long long end;

    if(pool->bits[next >> 3] & (1u << (next & 7))) {
      pool->next++;
      continue;
    }
    /* A range that a previous stop left half-written resumes at the byte it
     * reached, not at its start. This is the difference between a pause costing
     * the bytes still in flight and a pause costing the whole file. */
    begin = (long long)next * SEG_BYTES + pool->part[next];
    end = (long long)next * SEG_BYTES + SEG_BYTES - 1;
    if(end >= pool->total) {
      end = pool->total - 1;
    }
    pool->next++;
    if(begin > end) {
      /* Already whole but the bit was lost; adopt it instead of asking for an
       * empty range, which some CDNs answer 416. */
      pool->bits[next >> 3] |= (unsigned char)(1u << (next & 7));
      pool->part[next] = 0;
      pool->complete++;
      continue;
    }
    r->idx = next;
    r->begin = begin;
    r->end = end;
    r->offset = 0;
    r->errbody_len = 0;
    r->errbody[0] = 0;
    return 1;
  }
  return 0;
}

/* A pool worker: claim, fetch one range (up to 4 tries), record the result in
 * the map, and claim the next. Exits when nothing is left, the file is
 * cancelled, or any range failed for good. */
static void *
seg_worker(void *arg) {
  seg_pool_worker *w = (seg_pool_worker *)arg;
  seg_range *r = &w->r;
  seg_pool *pool = w->pool;
  int attempt;

  w->rc = 0;
  for(;;) {
    int got = 0;

    pthread_mutex_lock(&pool->lock);
    if(pool->result == 0 && !pool->cancelled && !r->t->cancel) {
      got = seg_claim(pool, r);
    }
    pthread_mutex_unlock(&pool->lock);
    if(!got) {
      pthread_mutex_lock(&pool->lock);
      if(r->t->cancel && pool->result == 0) {
        pool->result = -2;
        pool->cancelled = 1;
        pool->abort = 1;
      }
      pthread_mutex_unlock(&pool->lock);
      break;
    }
    w->rc = -1;
    for(attempt = 1; attempt <= 4; attempt++) {
      w->rc = seg_fetch(r);
      /* 0 done, -2 cancelled, -3 permanent, -4 baidu wants a fresh link: all
       * end this range. Only -1 (a transport drop) is worth retrying here. */
      if(w->rc != -1) {
        break;
      }
      if(r->t->cancel || pool->abort) {
        w->rc = -2;
        break;
      }
      if(attempt < 4) {
        sleep((unsigned)(1u << (unsigned)(attempt - 1)));
      }
    }
    /* Marked in memory only. The map is written once, at the stop, after the
     * data has been fsynced - a range bit that reaches the disk before its
     * bytes do is a hole every later run believes is complete, and the reverse
     * (bytes on disk, no bit yet) costs nothing but a re-fetch of that range.
     * Doing the fsync per range instead would put eight connections through a
     * console filesystem's flush every few seconds for no safety it does not
     * already have here. */
    pthread_mutex_lock(&pool->lock);
    if(w->rc == 0 && r->idx >= 0 && r->idx < pool->nbits &&
       r->offset == r->end - r->begin + 1 &&
       !(pool->bits[r->idx >> 3] & (1u << (r->idx & 7)))) {
      pool->bits[r->idx >> 3] |= (unsigned char)(1u << (r->idx & 7));
      pool->part[r->idx] = 0;
      pool->complete++;
    }
    /* A range that stopped halfway keeps its offset here; it is folded into the
     * saved map at the stop, once the data behind it has been synced. The offset
     * is cumulative within the range: this attempt may have started mid-range.
     * Recorded whether the range failed, was cancelled, or came back 416 - in
     * every case the bytes below that offset are real. */
    if(r->idx >= 0 && r->idx < pool->nbits &&
       !(pool->bits[r->idx >> 3] & (1u << (r->idx & 7)))) {
      pool->part[r->idx] = (r->begin - (long long)r->idx * SEG_BYTES) + r->offset;
    }
    if(w->rc != 0 && pool->result == 0) {
      pool->result = w->rc;
      if(w->rc == -2) {
        pool->cancelled = 1;
      }
      /* A failure ends the whole run, so siblings stop their in-flight ranges
       * now instead of each finishing a 32 MiB range first; their byte offsets
       * are still recorded below and saved in the map. */
      pool->abort = 1;
    }
    pthread_mutex_unlock(&pool->lock);
    if(w->rc != 0) {
      break;
    }
  }
  return NULL;
}

/* Segmented download of one file. Returns the same codes as dl_attempt.
 *
 * The .part keeps the shape 0.12.8 gave it: preallocated to the file's full
 * size, each range written in place with pwrite, resumed in place. What is new
 * is the range map - it, and not the file's length, says which ranges still
 * have to be fetched, so a pause costs at most the ranges that were in flight
 * at that moment instead of everything.
 *
 * `disk` is the .part's length before preallocation. It is only used to reject
 * a map that claims bytes the file no longer holds. */
static int
dl_segmented(dl_task *t, int fd, long long disk, long long total, int conns) {
  int n = (int)((total + SEG_BYTES - 1) / SEG_BYTES);
  int result = 0;
  long long done_bytes = 0;
  long long part_bytes = 0;
  int i;
  seg_pool pool;
  seg_pool_worker *w = NULL;
  char hdrs[QUARK_COOKIE_MAX + 96];
  const char *ua;

  if(conns < 1 || conns > SEG_CONNS) {
    conns = SEG_CONNS;
  }

  if(n <= 0) {
    return 0;
  }
  if(n > 4096) {
    snprintf(t->err, sizeof(t->err), "文件分片过多");
    return -3;
  }

  /* Pre-size the file so pwrite to a high offset cannot run off the end and the
   * final size is right even while the tail ranges are still unwritten. */
  if(ftruncate(fd, (off_t)total) != 0) {
    snprintf(t->err, sizeof(t->err), "预分配失败: %s", strerror(errno));
    return -3;
  }

  ua = task_ua(t);
  hdr_snapshot_for(t, hdrs, sizeof(hdrs));

  memset(&pool, 0, sizeof(pool));
  pthread_mutex_init(&pool.lock, NULL);
  pool.total = total;
  pool.bd = task_src(t) == DL_SRC_BAIDU;
  pool.nbits = n;
  pool.fd = fd;
  pool.t = t;
  pool.ua = ua;
  snprintf(pool.url, sizeof(pool.url), "%s", t->url);
  snprintf(pool.hdrs, sizeof(pool.hdrs), "%s", hdrs);
  pool.bits = (unsigned char *)calloc((size_t)((n + 7) / 8), 1);
  pool.part = (long long *)calloc((size_t)n, sizeof(long long));
  if(!pool.bits || !pool.part) {
    free(pool.bits);
    free(pool.part);
    pthread_mutex_destroy(&pool.lock);
    snprintf(t->err, sizeof(t->err), "内存不足");
    return -3;
  }
  map_path(pool.mapfile, sizeof(pool.mapfile), t);
  pool.complete = map_load(pool.mapfile, total, disk, pool.bits, pool.part, n);
  if(pool.complete < 0) {
    /* No map, or one this run cannot trust. The only thing still known to be
     * real is a contiguous run from byte 0: that is what a single-connection
     * download writes, and what a .part truncated by an older version leaves
     * behind. Ranges entirely inside it are adopted rather than fetched again.
     * A .part as long as the file is excluded here - it is preallocation, and
     * nothing about it can be trusted. */
    pool.complete = 0;
    if(disk > 0 && disk < total) {
      for(i = 0; i < n; i++) {
        long long e = (long long)(i + 1) * SEG_BYTES;

        if(e > total) {
          e = total;
        }
        if(e > disk) {
          break;
        }
        pool.bits[i >> 3] |= (unsigned char)(1u << (i & 7));
        pool.complete++;
      }
      if(pool.complete > 0) {
        boot_trace("下载 %s：没有位图，沿用已有的前 %d 片（.part %lld 字节）",
                   t->name, pool.complete, disk);
      }
    }
  }
  for(i = 0; i < n; i++) {
    long long b = (long long)i * SEG_BYTES;
    long long e = b + SEG_BYTES;
    long long got;

    if(e > total) {
      e = total;
    }
    if(pool.bits[i >> 3] & (1u << (i & 7))) {
      done_bytes += e - b;
    } else {
      got = pool.part[i];
      if(got > e - b) {
        got = e - b;
      }
      if(got > 0) {
        part_bytes += got;
      }
    }
  }
  done_bytes += part_bytes;
  t->done = done_bytes;
  boot_trace("下载 %s：分片 %d 片（每片 %lld 字节），已完成 %d 片 / %lld 字节（另有 %lld 字节留在未完成的片里），登录头=%s",
             t->name, n, SEG_BYTES, pool.complete, done_bytes - part_bytes,
             part_bytes, ua ? (hdrs[0] ? "是" : "否（没有会话 cookie）") : "不需要");

  w = (seg_pool_worker *)calloc((size_t)conns, sizeof(*w));
  if(!w) {
    free(pool.part);
    free(pool.bits);
    pthread_mutex_destroy(&pool.lock);
    snprintf(t->err, sizeof(t->err), "内存不足");
    return -3;
  }

  /* `conns` workers, created once. Ranges are claimed under the lock, so a
   * fast worker simply takes the next one instead of waiting on a signal. */
  for(i = 0; i < conns; i++) {
    seg_range *r = &w[i].r;

    w[i].pool = &pool;
    w[i].rc = 0;
    r->t = t;
    r->fd = fd;
    r->idx = -1;
    r->pool = &pool;
    r->ua = ua;
    snprintf(r->url, sizeof(r->url), "%s", pool.url);
    snprintf(r->hdrs, sizeof(r->hdrs), "%s", pool.hdrs);
    if(pthread_create(&w[i].th, NULL, seg_worker, &w[i]) != 0) {
      snprintf(t->err, sizeof(t->err), "无法创建分片线程");
      pthread_mutex_lock(&pool.lock);
      pool.result = -3;
      pthread_mutex_unlock(&pool.lock);
      break;
    }
    w[i].started = 1;
  }
  for(i = 0; i < conns; i++) {
    if(w[i].started) {
      pthread_join(w[i].th, NULL);
    }
  }
  if(pool.result != 0) {
    result = pool.result;
  }

  /* Recomputed from the map after the joins: a range that finished while the
   * workers were draining still counts, and this is the only number a resume
   * can trust - not the length (preallocated) and not the prefix (ranges land
   * out of order, and range zero is often the last one to write). */
  done_bytes = 0;
  part_bytes = 0;
  pool.complete = 0;
  for(i = 0; i < n; i++) {
    long long b = (long long)i * SEG_BYTES;
    long long e = b + SEG_BYTES;
    long long got;

    if(e > total) {
      e = total;
    }
    if(pool.bits[i >> 3] & (1u << (i & 7))) {
      pool.complete++;
      done_bytes += e - b;
    } else {
      got = pool.part[i];
      if(got > e - b) {
        got = e - b;
      }
      if(got > 0) {
        part_bytes += got;
      }
    }
  }
  done_bytes += part_bytes;
  t->done = done_bytes;

  if(pool.complete == n) {
    /* Every range reported its full span before its bit was set, so the file
     * holds all of it. The map stays until the rename lands: if the rename
     * fails, the next attempt must still know what is on disk. */
    result = 0;
  } else if(result == 0) {
    /* The pool ended with ranges unfetched and nothing to report. Not a
     * success: a hollow file renamed as 完成 is the bug this whole mechanism
     * exists to make impossible. */
    result = -1;
  }
  if(result != 0) {
    /* Nothing is truncated and nothing is thrown away. An earlier version cut
     * the .part back to the end of the last finished range, which sounds
     * harmless and is the reason 继续 restarted: when a stop lands before the
     * first range is whole - eight connections sharing a slow link, which is
     * the normal case - the last finished range is the zeroth, and the cut is
     * to zero bytes. The bytes of an unfinished range are addressed by its own
     * offset, so keeping them costs nothing but the space that was already
     * preallocated. */
    /* A true cancel (not a pause: dl_pause also sets cancel to abort the
     * transport) deletes the files itself, so do not write a map back after
     * the user already asked for the bytes to be gone. */
    if(!t->cancel || t->pause) {
      if(fsync(fd) != 0) {
        boot_trace("下载 %s：.part 落盘失败：%s", t->name, strerror(errno));
      }
      map_save(pool.mapfile, total, pool.bits, pool.part, n);
    }
    boot_trace("下载 %s：未完成（rc=%d），%d/%d 片已完成，保留 %lld/%lld 字节（其中 %lld 在未完成的片里）",
               t->name, result, pool.complete, n, done_bytes, total, part_bytes);
  }

  free(w);
  free(pool.part);
  free(pool.bits);
  pthread_mutex_destroy(&pool.lock);
  return result;
}

/* Asks the server for the file's total size without downloading the file. A
 * one-byte Range probe learns the size from Content-Range and proves the server
 * honours ranges; the sink aborts after the first byte so a server that ignores
 * Range (200 + whole file) is cut off instead of streamed. Returns 0 when the
 * server ranges (206), 1 when it does not (200), or a negative code on failure.
 * On 0/1, *total holds the full size. */
/* The probe wants the headers, not the body, so its sink aborts on the first
 * chunk. What it must not silently drop is the body of a *refusal*: Baidu
 * answers a dead link with a JSON error_code that names the reason (31326 UA,
 * 31360 expired, 31362 truncated signature, 31119/31329 blacklist), and this
 * callback is the only place those bytes pass through. A 403 with nothing
 * recorded forced a whole rebuild-and-reinstall to learn what one field says. */
typedef struct {
  char body[220];
  int len;
} probe_sink;

static int
probe_abort(void *ctx, const void *data, size_t len) {
  probe_sink *s = (probe_sink *)ctx;
  size_t room;

  if(s && data) {
    room = sizeof(s->body) - 1 - (size_t)s->len;
    if(room > len) {
      room = len;
    }
    if(room > 0) {
      memcpy(s->body + s->len, data, room);
      s->len += (int)room;
      s->body[s->len] = 0;
    }
  }
  /* One byte is enough to have learned the size from the headers. */
  return 1;
}

/* The first non-zero integer after "error_code" or "errno" in a refusal body.
 * Only the number goes into the queue line - t->err is 140 bytes and the body
 * is not - but the number is the whole answer. */
static int
refusal_code(const char *body) {
  static const char *keys[2] = {"\"error_code\":", "\"errno\":"};
  int k;

  for(k = 0; k < 2; k++) {
    const char *p = body ? strstr(body, keys[k]) : NULL;

    if(p) {
      char *end = NULL;
      long v;

      p += strlen(keys[k]);
      while(*p == ' ' || *p == '"') {
        p++;
      }
      v = strtol(p, &end, 10);
      if(end != p) {
        return (int)v;
      }
    }
  }
  return 0;
}

static int
dl_probe_total(dl_task *t, const char *hdrs, const char *ua, long long *total) {
  http_req req;
  http_result res;
  probe_sink ps;

  *total = -1;
  memset(&ps, 0, sizeof(ps));
  memset(&res, 0, sizeof(res));
  memset(&req, 0, sizeof(req));
  req.url = t->url;
  /* bytes=1-2: a non-zero start so a server that only ranges on a non-zero
   * offset (and the test mock) still answers 206, which is what proves ranges
   * work. The two bytes are discarded; the size comes from Content-Range. */
  req.range_from = 1;
  req.range_end = 2;
  req.write = probe_abort; /* stop after the first byte */
  req.write_ctx = &ps;
  req.abort = &t->cancel;
  req.timeout_ms = 15000;
  if(ua) {
    req.user_agent = ua;
    if(hdrs[0]) {
      req.extra_headers = hdrs;
    }
  }
  /* The probe's write callback aborts the body on purpose, so http_perform
   * returns < 0; the status and size are still in `res`. */
  http_perform(&req, &res);
  if(res.total > 0) {
    *total = res.total;
  } else if(res.length > 0) {
    *total = res.length;
  }
  if(res.status == 400 || res.status == 401 || res.status == 403 ||
     res.status == 404 || res.status == 410 || res.status == 412) {
    int code = refusal_code(ps.body);
    /* Baidu's CDN answers a freshly minted link with 403/412 often enough that
     * treating every refusal as permanent is what made downloads "fail all the
     * time". Only the blacklist codes are truly permanent; anything else gets a
     * fresh link on the worker's next attempt. Return -4 so the caller knows to
     * try the other link flavour once before handing it back as retryable. */
    int bd_retry = task_src(t) == DL_SRC_BAIDU &&
                   (res.status == 403 || res.status == 412) &&
                   code != BD_CODE_BLACKLIST_A && code != BD_CODE_BLACKLIST_B;

    if(res.status == 412) {
      if(code) {
        snprintf(t->err, sizeof(t->err),
                 "HTTP 412：CDN 拒绝（%d），请回网盘页重新加入", code);
      } else {
        snprintf(t->err, sizeof(t->err),
                 "HTTP 412：CDN 拒绝，请回网盘页重新加入（会换新直链）");
      }
    } else if(code) {
      snprintf(t->err, sizeof(t->err), "HTTP %d：链接无效或已过期（服务端 %d）",
               res.status, code);
    } else {
      snprintf(t->err, sizeof(t->err), "HTTP %d：链接无效或已过期", res.status);
    }
    boot_trace("探测失败 %s：HTTP %d 重定向 %d 次，链接 %u 字节，实到 %u 字节，"
               "code=%d 响应体=%.150s",
               t->name, res.status, res.redirects, (unsigned)strlen(t->url),
               (unsigned)strlen(res.final_url), code, ps.body);
    return bd_retry ? -4 : -3;
  }
  if(res.status != 200 && res.status != 206) {
    if(res.status == 0 && res.err[0]) {
      /* Transport failed before any status line (connection refused, TLS). */
      snprintf(t->err, sizeof(t->err), "%s", res.err);
      return t->cancel ? -2 : -1;
    }
    snprintf(t->err, sizeof(t->err), "HTTP %d", res.status);
    return res.status == 412 ? -3 : -1;
  }
  return res.status == 206 ? 0 : 1;
}

/* Renames the .part into place, but only when the bytes on disk really are all
 * of them. Every "this download is finished" path goes through here.
 *
 * The reason it exists: a segmented .part is pre-sized to the file's full
 * length, so its size is not evidence of anything until the last range lands.
 * Renaming on the strength of a state flag is how "暂停 → 继续" became "立刻
 * 完成" with a hollow file occupying its full size. One length check in front
 * of the rename makes that shape unreachable, whatever put the flag there.
 *
 * Returns 0 done, -1 retry, -3 permanent. */
static int
finish_file(dl_task *t, const char *part, const char *final) {
  struct stat st;

  if(t->total > 0 && stat(part, &st) == 0 &&
     (long long)st.st_size != t->total) {
    snprintf(t->err, sizeof(t->err), "只到 %lld / %lld 字节，不当作完成",
             (long long)st.st_size, t->total);
    boot_trace("下载 %s：不改名，磁盘 %lld 字节，应为 %lld", t->name,
               (long long)st.st_size, t->total);
    /* Permanent: the same bytes would be renamed on the next attempt. */
    return -3;
  }
  if(rename(part, final) != 0) {
    snprintf(t->err, sizeof(t->err), "重命名失败: %s", strerror(errno));
    return -1;
  }
  /* The range map described a .part that no longer exists under that name.
   * Left behind it would make a later download of the same file skip ranges. */
  {
    char mpath[1024];

    map_path(mpath, sizeof(mpath), t);
    if(mpath[0]) {
      unlink(mpath);
    }
  }
  return 0;
}


/* Collapses a segmented .part to the bytes contiguous from offset 0: whole
 * ranges from the start, plus how far the first unfinished one got. Used when
 * Baidu refuses four connections outright and the download falls back to the
 * single-connection path, which resumes from a byte offset rather than a map.
 * Returns the new length (also the offset that path resumes from), or -1. */
static long long
seg_collapse_prefix(const char *mapfile, int fd, long long total) {
  int n = (int)((total + SEG_BYTES - 1) / SEG_BYTES);
  unsigned char *bits;
  long long *part;
  long long prefix = 0;
  int i;

  if(n <= 0) {
    return 0;
  }
  bits = (unsigned char *)calloc((size_t)((n + 7) / 8), 1);
  part = (long long *)calloc((size_t)n, sizeof(long long));
  if(bits && part && map_load(mapfile, total, total, bits, part, n) >= 0) {
    for(i = 0; i < n; i++) {
      long long b = (long long)i * SEG_BYTES;
      long long e = b + SEG_BYTES;
      long long got;

      if(e > total) {
        e = total;
      }
      if(bits[i >> 3] & (1u << (i & 7))) {
        prefix = e;
        continue;
      }
      got = part[i];
      if(got > e - b) {
        got = e - b;
      }
      if(got > 0) {
        prefix = b + got;
      }
      break;
    }
  }
  free(bits);
  free(part);
  if(prefix < 0 || prefix > total) {
    prefix = 0;
  }
  if(ftruncate(fd, (off_t)prefix) != 0) {
    return -1;
  }
  if(mapfile[0]) {
    unlink(mapfile);
  }
  return prefix;
}

/* Mints a fresh baidu download link into t->url. Once the signed filemetas
 * dlink has been refused on this network the classic PCS endpoint (Cookie auth,
 * 302 to a baidupcs.com edge) is preferred; otherwise the plain signed link is
 * asked for first and dlna is the fallback inside bd_direct_fresh. Returns 0 on
 * success, -1 with qerr filled when no link could be obtained. */
static int
bd_mint_link(dl_task *t, int *used_dlna, int *used_classic, char *qerr,
             size_t qcap) {
  char fresh[BD_URL_MAX];

  qerr[0] = 0;
  *used_dlna = 0;
  *used_classic = 0;
  if(g_bd_classic &&
     bd_classic_url(t->srcpath, fresh, sizeof(fresh), qerr, qcap) == 0) {
    snprintf(t->url, sizeof(t->url), "%s", fresh);
    *used_classic = 1;
    boot_trace("百度直链 %s：走经典通道（Cookie 鉴权），链接 %u 字节", t->name,
               (unsigned)strlen(t->url));
    return 0;
  }
  if(bd_direct_fresh(t->srcpath, fresh, sizeof(fresh), used_dlna, qerr, qcap)) {
    return -1;
  }
  snprintf(t->url, sizeof(t->url), "%s", fresh);
  /* The path we asked for and the link we got, in one line. A 403 from the
   * CDN is answered by the link, not by the cookie, so the two facts that
   * matter are "did the path resolve to this file" and "what host did the
   * link point at". Neither is recoverable after the fact. */
  boot_trace("百度直链 %s：路径 %.180s → %u 字节，%s，%s，主站 %s", t->name,
             t->srcpath, (unsigned)strlen(t->url),
             *used_dlna ? "dlna" : "普通",
             strstr(t->url, "sign=") ? "带签名" : "无签名",
             strstr(t->url, "d.pcs.baidu.com") ? "d.pcs"
             : (strstr(t->url, "pan.baidu.com") ? "pan" : "其它"));
  return 0;
}

/* 0 done, -1 retry, -2 cancelled, -3 permanent, -4 probe refused but a fresh
 * baidu link may work (never leaves this file; -1 is returned to the worker). */
static int
dl_attempt(dl_task *t) {
  /* dir (300) + name (512) + a slash and ".part" suffix. The name can now be a
   * relative path, so this has to be able to hold the whole thing. */
  char part[1024];
  char final[1024];
  struct stat st;
  sink_ctx sink;
  http_result res;
  http_req req;
  long long have = 0;
  long long free_bytes;
  /* Which request flavour produced this task's baidu link: 0 the plain
   * /api/filemetas form, 1 the older dlna one. Only remembered so a CDN
   * refusal can be answered by asking the other way round. */
  int used_dlna = 0;
  /* 1 when t->url is the classic PCS endpoint rather than a minted dlink. */
  int used_classic = 0;
  int fd;
  /* Off the heap and off the queue's lock: a task reads its header block once,
   * then spends minutes streaming. Threads here are pthread_create'd, so a few
   * more kilobytes of frame is not the hazard it is inside the web server. */
  char hdrs[QUARK_COOKIE_MAX + 96];
  const char *ua;

  if(path_join(part, sizeof(part), t->dir, t->name, ".part") ||
     path_join(final, sizeof(final), t->dir, t->name, "")) {
    snprintf(t->err, sizeof(t->err), "目标路径过长");
    return -3;
  }
  /* A cancel can land between pump starting this thread and the first open();
   * without this check the task would create a fresh .part after cancel had
   * already cleaned up. */
  if(t->cancel) {
    return -2;
  }
  /* A name can now carry a relative path ("剧集/第01话/第03集.mkv"). The base
   * directory was made at add time, but the folders under it are made here,
   * right before the first write, so the tree the file came from is recreated
   * on disk. */
  {
    const char *slash = strrchr(t->name, '/');

    if(slash && slash != t->name) {
      char parent[1024];
      char rel[512];
      size_t n = (size_t)(slash - t->name);

      if(n >= sizeof(rel)) {
        n = sizeof(rel) - 1;
      }
      memcpy(rel, t->name, n);
      rel[n] = 0;
      if(path_join(parent, sizeof(parent), t->dir, rel, "") == 0 &&
         mkdirs(parent) != 0) {
        snprintf(t->err, sizeof(t->err), "无法创建目录 %s: %s", parent,
                 strerror(errno));
        return -3;
      }
    }
  }
  if(stat(final, &st) == 0 && st.st_size > 0) {
    t->done = (long long)st.st_size;
    t->total = t->done;
    snprintf(t->err, sizeof(t->err), "文件已存在，跳过");
    return 0;
  }
  if(stat(part, &st) == 0 && st.st_size > 0) {
    have = (long long)st.st_size;
  }
  free_bytes = disk_free(t->dir);
  if(free_bytes >= 0 && free_bytes < (64LL << 20)) {
    snprintf(t->err, sizeof(t->err), "剩余空间不足 64 MB（%lld MB）",
             free_bytes >> 20);
    return -3;
  }

  fd = open(part, O_RDWR | O_CREAT, 0777);
  if(fd < 0) {
    snprintf(t->err, sizeof(t->err), "无法写入 %s: %s", part, strerror(errno));
    return -3;
  }
  /* open()'s mode is masked by the umask same as mkdir's, and a resumed file
   * keeps whatever mode it was created with. Set it explicitly so a download
   * ends up with the same permissions as everything else under /data/homebrew
   * - which is also what lets a tool on the console replace or rename it. */
  (void)fchmod(fd, 0777);
  if(t->cancel) {
    close(fd);
    return -2;
  }

  /* A fid-queued file mints its direct link here, at the moment it actually
   * starts, instead of at add time. That is what keeps a file that waited in
   * the queue behind several 4 GB downloads from being handed an expired
   * signature (HTTP 412). The link may already hold a value from an earlier
   * attempt or a restart; it is refreshed either way so the signature and the
   * cookie are both current. */
  if(task_src(t) == DL_SRC_BAIDU && t->srcpath[0]) {
    char qerr[300];

    /* Baidu mints from the path, not an id, and returns a link signed for the
     * netdisk UA. Nothing is published back here: unlike quark, the download
     * endpoint does not rotate the session, so the header block set at login
     * is still current. */
    if(bd_mint_link(t, &used_dlna, &used_classic, qerr, sizeof(qerr))) {
      snprintf(t->err, sizeof(t->err), "换直链失败：%.80s", qerr);
      boot_trace("百度换直链失败 %s：路径 %.200s → %.120s", t->name, t->srcpath,
                 qerr);
      close(fd);
      return -1;
    }
  } else if(t->fid[0]) {
    char fresh[QUARK_URL_MAX];
    char qerr[300];

    if(quark_direct_fresh(t->fid, fresh, sizeof(fresh), qerr, sizeof(qerr))) {
      snprintf(t->err, sizeof(t->err), "换直链失败：%s", qerr);
      close(fd);
      /* Not permanent: a transient network failure should let the worker's
       * retry loop have another go; a lost login is still not a reason to
       * discard the task's bytes. */
      return -1;
    }
    snprintf(t->url, sizeof(t->url), "%s", fresh);
    /* The link was minted under a possibly-rotated cookie; publish it so this
     * download (and the next fid-queued one) fetches with the value the CDN
     * just checked the signature against. */
    dl_set_cookie(quark_download_cookie());
  }

  ua = task_ua(t);
  hdr_snapshot_for(t, hdrs, sizeof(hdrs));
  if(t->cancel) {
    close(fd);
    return -2;
  }

  /* Learn the size before choosing a path: a big file is split into ranges and
   * fetched over several connections (a single connection is CDN-throttled),
   * a small one is read in one go. The probe also proves the server honours
   * Range, which the segmented path depends on. */
  {
    long long total = -1;
    int prc = dl_probe_total(t, hdrs, ua, &total);

    if((prc == -3 || prc == -4) && task_src(t) == DL_SRC_BAIDU &&
       t->srcpath[0]) {
      char again[BD_URL_MAX];
      char qerr[300];

      /* Some networks get 403 31362 "sign error" on every signed dlink the
       * filemetas endpoint mints, across every CDN edge, while the classic
       * PCS endpoint (Cookie auth, 302 to a baidupcs.com edge) serves the
       * same file. Try that once before handing the refusal back; remember it
       * when it works so the rest of the queue skips the dead signed host. */
      if(prc == -4 && !used_classic &&
         bd_classic_url(t->srcpath, again, sizeof(again), qerr,
                        sizeof(qerr)) == 0) {
        snprintf(t->url, sizeof(t->url), "%s", again);
        used_classic = 1;
        total = -1;
        boot_trace("百度直链 %s：签名直链被拒（%.60s），改用经典通道重试",
                   t->name, t->err);
        prc = dl_probe_total(t, hdrs, ua, &total);
        if(prc >= 0) {
          g_bd_classic = 1;
          boot_trace("百度经典通道可用（HTTP %s），后续百度任务直接走经典通道",
                     prc == 0 ? "206" : "200");
        } else {
          boot_trace("百度经典通道也被拒：%.80s", t->err);
        }
      }
      /* A baidu link minted the plain way that the CDN refuses gets one more
       * chance the other way round. The two flavours are not interchangeable on
       * Baidu's side - one is watched for scraping, the other is what a download
       * client asks for - and which one a given file answers to is not something
       * the caller can know in advance. One extra mint on a failure costs an API
       * call; the alternative was a folder of six files all reporting "链接无效"
       * with the same bytes fetchable a second earlier. */
      if((prc == -3 || prc == -4) && !used_dlna) {
        if(bd_direct_fresh_dlna(t->srcpath, again, sizeof(again), qerr,
                                sizeof(qerr)) == 0) {
          snprintf(t->url, sizeof(t->url), "%s", again);
          used_dlna = 1;
          total = -1;
          boot_trace("百度直链 %s：普通方式被拒（%.60s），改用 dlna 重取后重试",
                     t->name, t->err);
          prc = dl_probe_total(t, hdrs, ua, &total);
        } else {
          boot_trace("百度直链 %s：普通方式被拒，dlna 也换不到：%.100s", t->name,
                     qerr);
        }
      }
      /* The classic channel was the sticky choice this time and it failed;
       * drop the preference so the next attempt goes back to filemetas. */
      if(prc < 0 && used_classic) {
        g_bd_classic = 0;
      }
    }
    if(prc < 0) {
      close(fd);
      /* -4 is "the CDN refused this link but a fresh one may work". The worker
       * retries dl_attempt (which mints a new link) instead of failing the task
       * on the first 403/412. */
      return prc == -4 ? -1 : prc;
    }
    /* The probe succeeded, possibly on a fallback link (classic PCS after the
     * signed dlink was refused). The refusal text was only meant for the log:
     * leaving it in t->err made the page show "HTTP 403 ... 31362" over a
     * download that was actually running. */
    t->err[0] = 0;
    if(total > 0) {
      t->total = total;
    }
    /* All three sources use the segmented engine: 8 connections for quark and
     * pasted links, 4 for baidu. Baidu's CDN plays by Range as the probe just
     * proved and four ranges share one signed link; when the CDN refuses a
     * range with 403/412 the attempt mints a fresh link and resumes from the
     * saved map, and when four connections are refused outright the contiguous
     * prefix is kept and the single-connection path below finishes the file.
     * A file under SEG_MIN_BYTES still goes straight to single connection. */
    if(total >= SEG_MIN_BYTES && prc == 0) {
      int conns = task_src(t) == DL_SRC_BAIDU ? SEG_CONNS_BD : SEG_CONNS;
      int bd_refreshes = 0;
      int seg;

      for(;;) {
        seg = dl_segmented(t, fd, have, total, conns);
        if(seg != -4 || task_src(t) != DL_SRC_BAIDU || t->cancel ||
           bd_refreshes >= BD_SEG_REFRESH) {
          break;
        }
        {
          char again_err[300];
          int dlna = 0;
          int classic = 0;

          bd_refreshes++;
          if(bd_mint_link(t, &dlna, &classic, again_err, sizeof(again_err)) ==
             0) {
            used_dlna = dlna;
            used_classic = classic;
            t->err[0] = 0;
            /* The .part stays preallocated to `total`; the saved map, not its
             * length, is the resume point on the re-entry. */
            have = total;
            boot_trace("百度 %s：分片被 403/412 拒绝，换新直链续传（第 %d 次），"
                       "已完成 %lld/%lld 字节",
                       t->name, bd_refreshes, t->done, total);
            continue;
          }
          snprintf(t->err, sizeof(t->err), "换直链失败：%.80s", again_err);
          boot_trace("百度 %s：分片被拒后换直链失败：%.80s", t->name, again_err);
          seg = -4;
          break;
        }
      }
      if(seg == 0) {
        if(fsync(fd) != 0) {
          int saved = errno;

          close(fd);
          snprintf(t->err, sizeof(t->err), "落盘失败: %s", strerror(saved));
          return -1;
        }
        close(fd);
        if(t->total <= 0) {
          t->total = t->done;
        }
        {
          int frc = finish_file(t, part, final);

          if(frc != 0) {
            return frc;
          }
        }
        t->err[0] = 0;
        return 0;
      }
      if(task_src(t) == DL_SRC_BAIDU && seg == -4 && !t->cancel) {
        /* Four connections are refused even with a fresh link. Keep what is
         * contiguous from byte 0 and let the single-connection path resume
         * from there - the file still finishes, just slower. */
        char mpath[1024];
        long long prefix;

        map_path(mpath, sizeof(mpath), t);
        prefix = seg_collapse_prefix(mpath, fd, total);
        if(prefix < 0) {
          snprintf(t->err, sizeof(t->err), "整理 .part 失败: %s",
                   strerror(errno));
          close(fd);
          return -1;
        }
        have = prefix;
        t->done = prefix;
        t->err[0] = 0;
        boot_trace("百度 %s：4 连接仍被拒，降回单连接，从 %lld 字节续传", t->name,
                   prefix);
      } else {
        /* A segmented failure: -2/-3 fall through to the worker's state
         * machine; -1 means "retry the whole file". */
        close(fd);
        if(seg == -4) {
          return t->cancel ? -2 : -1;
        }
        return seg;
      }
    }
  }

  /* Single connection: seek to the resume offset and stream the rest.
   *
   * A .part as long as the whole file cannot be a finished download - finished
   * ones are renamed out of the way - so what is left at full length is the
   * preallocation of a segmented run that stopped before its map existed, or
   * one whose ranges the server will no longer serve. Its bytes cannot be told
   * apart from holes here, and resuming at its end is what once turned 继续 into
   * an instant 完成, so this path starts over and says so. */
  /* `total` was scoped to the probe above; the task carries the same number. */
  if(t->total > 0 && have >= t->total) {
    boot_trace("下载 %s：.part 有 %lld 字节，文件 %lld 字节，按预分配重置",
               t->name, have, t->total);
    if(ftruncate(fd, 0) != 0) {
      snprintf(t->err, sizeof(t->err), "重置 .part 失败: %s", strerror(errno));
      close(fd);
      return -3;
    }
    have = 0;
  }
  if(lseek(fd, have, SEEK_SET) < 0) {
    snprintf(t->err, sizeof(t->err), "定位失败: %s", strerror(errno));
    close(fd);
    return -3;
  }

  memset(&sink, 0, sizeof(sink));
  sink.fd = fd;
  sink.t = t;
  sink.res = &res;
  sink.have = have;
  sink.first = 1;

  memset(&req, 0, sizeof(req));
  req.url = t->url;
  req.range_from = have;
  req.write = sink_write;
  req.write_ctx = &sink;
  req.abort = &t->cancel;
  req.timeout_ms = 15000;
  if(ua) {
    req.user_agent = ua;
    if(hdrs[0]) {
      req.extra_headers = hdrs;
    }
  }
  /* One line per attempt, because the interesting failure here is invisible
   * from the queue: a link that resolves fine and then downloads nothing. With
   * the header state, the resume offset and the length of the link on the
   * record, boot.log says whether the CDN was given the three things it asks
   * for - and whether the link arrived whole. A signed URL that lost its tail
   * is answered 412 or "SignatureDoesNotMatch", which look like credential
   * problems and are not. */
  boot_trace("下载 %s：URL %u 字节，续传 %lld 字节，登录头=%s", t->name,
             (unsigned)strlen(t->url), have,
             ua ? (hdrs[0] ? "是" : "否（没有会话 cookie）") : "不需要");

  t->done = have;
  if(http_perform(&req, &res) < 0) {
    close(fd);
    snprintf(t->err, sizeof(t->err), "%s", res.err[0] ? res.err : "传输失败");
    return t->cancel ? -2 : -1;
  }
  if(res.total > 0) {
    t->total = res.total;
  } else if(res.length > 0) {
    t->total = res.length;
  }
  if(res.status == 416) {
    /* The .part already holds everything the server has - or, since a 416 is
     * also what a Range starting past EOF gets, it thinks it does. finish_file
     * is what tells those two apart: a preallocated .part is the wrong length
     * and is refused instead of being renamed into a hollow "完成". */
    int frc;

    close(fd);
    frc = finish_file(t, part, final);
    if(frc == 0) {
      t->done = t->total > 0 ? t->total : have;
      t->err[0] = 0;
      return 0;
    }
    return frc;
  }
  if(res.status == 400 || res.status == 401 || res.status == 403 ||
     res.status == 404 || res.status == 410) {
    int code = refusal_code(sink.errbody);
    /* Baidu's CDN hands out transient 403s for a signed link it has just
     * accepted on the probe; giving up on the first one is why single-file
     * downloads failed "often". A fresh link on the next attempt is the fix;
     * only the documented blacklist codes are permanent. */
    int bd_retry = task_src(t) == DL_SRC_BAIDU && res.status == 403 &&
                   code != BD_CODE_BLACKLIST_A &&
                   code != BD_CODE_BLACKLIST_B;

    close(fd);
    if(res.status == 403 && strstr(sink.errbody, "SignatureDoesNotMatch")) {
      /* The storage node recomputed the signature over what arrived and got a
       * different answer, so the string we hold is not the string it signed -
       * a link that lost bytes on the way, or one that has expired. Retrying
       * the same bytes cannot help; asking for a new link can, which is what
       * the retry button does. */
      snprintf(t->err, sizeof(t->err),
               "HTTP 403：直链签名不匹配，请回网盘页重新加入（会换新直链）");
    } else if(code) {
      snprintf(t->err, sizeof(t->err),
               "HTTP %d：链接无效或已过期（服务端 %d）", res.status, code);
    } else {
      snprintf(t->err, sizeof(t->err), "HTTP %d：链接无效或已过期",
               res.status);
    }
    boot_trace("下载失败 %s：HTTP %d 重定向 %d 次，实到 URL %u 字节 %.180s",
               t->name, res.status, res.redirects,
               (unsigned)strlen(res.final_url), sink.errbody);
    return bd_retry ? -1 : -3;
  }
  if(res.status != 200 && res.status != 206) {
    int code = refusal_code(sink.errbody);
    int bd_retry = task_src(t) == DL_SRC_BAIDU && res.status == 412 &&
                   code != BD_CODE_BLACKLIST_A &&
                   code != BD_CODE_BLACKLIST_B;

    close(fd);
    /* 412 is the CDN's anti-hotlink answer: the link is fine, the request did
     * not look like the browser download it was minted for. Named apart from a
     * generic status because the fix is not "retry", it is the headers - and
     * made permanent so the queue does not spend four attempts proving the
     * same point in eight seconds. Baidu gets a fresh link instead: its CDN
     * also uses 412 for links that have gone stale, and the next attempt mints
     * a new one. */
    if(res.status == 412) {
      if(code) {
        snprintf(t->err, sizeof(t->err),
                 "HTTP 412：CDN 拒绝（%d），请回网盘页重新加入（会换新直链）",
                 code);
      } else {
        snprintf(t->err, sizeof(t->err),
                 "HTTP 412：CDN 拒绝，请回网盘页重新加入（会换新直链）");
      }
    } else {
      snprintf(t->err, sizeof(t->err), "HTTP %d", res.status);
    }
    boot_trace("下载失败 %s：HTTP %d 重定向 %d 次，实到 URL %u 字节 %.180s",
               t->name, res.status, res.redirects,
               (unsigned)strlen(res.final_url), sink.errbody);
    if(bd_retry) {
      return -1;
    }
    return res.status == 412 ? -3 : -1;
  }
  if(fsync(fd) != 0) {
    int saved = errno;

    close(fd);
    snprintf(t->err, sizeof(t->err), "落盘失败: %s", strerror(saved));
    return -1;
  }
  if(close(fd) != 0) {
    snprintf(t->err, sizeof(t->err), "关闭文件失败: %s", strerror(errno));
    return -1;
  }
  if(t->total <= 0) {
    t->total = t->done;
  }
  {
    int frc = finish_file(t, part, final);

    if(frc != 0) {
      return frc;
    }
  }
  t->err[0] = 0;
  return 0;
}

/* Deletes the half-downloaded file and its range map. Only safe once no worker
 * can still write to them: either the task never started, or the worker has
 * already closed the descriptor and exited dl_attempt. Unlinking while the
 * worker is still running is what let it recreate the files after a cancel. */
static void
drop_partials(const dl_task *t) {
  char part[1024];

  if(path_join(part, sizeof(part), t->dir, t->name, ".part") == 0) {
    unlink(part);
  }
  {
    char map[1024];

    map_path(map, sizeof(map), t);
    if(map[0]) {
      unlink(map);
      snprintf(part, sizeof(part), "%s.tmp", map);
      unlink(part);
    }
  }
}

static void *
dl_worker(void *arg) {
  dl_task *t = (dl_task *)arg;
  int rc = -1;
  int attempt;
  int max_attempts = task_src(t) == DL_SRC_BAIDU ? 6 : 4;

  for(attempt = 1; attempt <= max_attempts; attempt++) {
    pthread_mutex_lock(&g_lock);
    t->attempts = attempt;
    pthread_mutex_unlock(&g_lock);

    rc = dl_attempt(t);
    if(rc == 0 || rc == -2 || rc == -3) {
      break;
    }
    if(t->cancel) {
      rc = -2;
      break;
    }
    if(attempt < max_attempts) {
      unsigned shift = (unsigned)(attempt - 1);

      if(shift > 3) {
        shift = 3;
      }
      sleep(1u << shift);
    }
  }

  pthread_mutex_lock(&g_lock);
  if(rc == 0) {
    /* Finished before the pause landed (the worker holds the lock here, so a
     * pause that raced it lost). Report done, not paused: the file is complete. */
    t->state = DL_DONE;
  } else if(t->pause) {
    /* Paused: the .part stays so the user can continue later. */
    t->state = DL_PAUSED;
    t->pause = 0;
    t->cancel = 0;
    if(!t->err[0]) {
      snprintf(t->err, sizeof(t->err), "已暂停");
    }
  } else if(t->cancel || rc == -2) {
    t->state = DL_CANCELED;
    if(!t->err[0]) {
      snprintf(t->err, sizeof(t->err), "已取消");
    }
    /* The worker is the last owner of the files: dl_cancel only flags the task
     * and leaves deletion here, after the descriptor is closed. */
    drop_partials(t);
    boot_trace("任务 #%d 已取消，.part / .part.map 已清理", t->id);
  } else {
    t->state = DL_FAILED;
    if(!t->err[0]) {
      snprintf(t->err, sizeof(t->err), "失败（%d 次尝试）", t->attempts);
    }
  }
  {
    /* Free the slot in this task's own budget: a link finishing must not look
     * like a drive slot came free, or the next drive file would start on top of
     * a download that is still running.
     *
     * The bound is the number of sources. It used to be 2, from when there were
     * two, so a baidu download released nothing when it ended: its budget stayed
     * full for the life of the process and every baidu task after the first sat
     * in "等待中" with nothing running and nothing said. */
    int slot = task_src(t) - 1;

    if(slot >= 0 && slot < DL_SRC_SLOTS) {
      if(g_running[slot] > 0) {
        g_running[slot]--;
      }
      /* One line per finished task, with the numbers that decide whether the
       * next one can start. "It just sits at 等待中" is a report with no evidence
       * in it; this line is the evidence, and it is the cheapest thing here. */
      boot_trace("任务 #%d %s：state=%d src=%d slot=%d running=%d/%d %.140s",
                 t->id, t->name, t->state, task_src(t), slot, g_running[slot],
                 g_limit[slot], t->err);
    }
  }
  pump_locked();
  save_locked();
  pthread_mutex_unlock(&g_lock);
  return NULL;
}

/* Counts what is actually running, from the tasks themselves.
 *
 * The counters above are an optimisation, and a counter that drifts up costs
 * more than it saves: it leaves a source permanently full, which looks exactly
 * like a queue that refuses to start - no error, no progress, just "等待中".
 * That is what the missing slot release did to baidu, so the truth is recounted
 * before every decision. A pass over DL_MAX entries costs nothing next to a
 * download, and it makes the number right by construction instead of by
 * remembering every path that could leak one. */
static void
recount_running_locked(void) {
  int i;

  memset(g_running, 0, sizeof(g_running));
  for(i = 0; i < g_count; i++) {
    const dl_task *t = &g_task[i];
    int slot;

    if(!t->id || t->state != DL_RUNNING) {
      continue;
    }
    slot = task_src(t) - 1;
    if(slot >= 0 && slot < DL_SRC_SLOTS) {
      g_running[slot]++;
    }
  }
}

static void
pump_locked(void) {
  int i;

  recount_running_locked();
  for(i = 0; i < g_count; i++) {
    dl_task *t = &g_task[i];
    int slot;
    pthread_attr_t attr;
    const pthread_attr_t *use = NULL;
    pthread_t th;
    int attr_ok;
    int started;

    if(!t->id || t->state != DL_QUEUED) {
      continue;
    }
    slot = task_src(t) - 1;
    if(slot < 0 || slot >= DL_SRC_SLOTS) {
      continue;
    }
    /* A baidu download with no session to fetch it with is a guaranteed 412,
     * and four of those turn into a failed task that looks like a broken
     * feature. Left queued instead, and started by dl_set_baidu_cookie the
     * moment a login lands - which is also what makes a baidu task restored
     * from downloads.txt wait for the session that the boot sequence loads a
     * few lines later. */
    if(task_src(t) == DL_SRC_BAIDU && !g_hdr_bd[0]) {
      continue;
    }
    /* Each source has its own budget, checked per candidate rather than by the
     * loop condition: a drive file must be skipped while the drive slots are
     * full even when the link budget has room, and vice versa. That is what the
     * counters are for, and why they are per source and recounted above. */
    if(g_running[slot] >= g_limit[slot]) {
      continue;
    }
    t->cancel = 0;
    t->attempts = 0;
    t->err[0] = 0;
    t->state = DL_RUNNING;
    /* One attempt's frame is around 30 KB - a 7 KB http_result (it carries the
     * cookie jar), a 7 KB copy of the header block, and the HTTP client's
     * scratch - and the platform's default thread stack is not something to
     * gamble a download on. Naming it is what keeps "works until a link needs
     * a big header block" from being a mystery on the console. */
    attr_ok = (pthread_attr_init(&attr) == 0);
    if(attr_ok && pthread_attr_setstacksize(&attr, 512u * 1024u) == 0) {
      use = &attr;
    }
    started = pthread_create(&th, use, dl_worker, t);
    if(attr_ok) {
      pthread_attr_destroy(&attr);
    }
    if(started != 0) {
      t->state = DL_FAILED;
      snprintf(t->err, sizeof(t->err), "无法创建下载线程");
      continue;
    }
    pthread_detach(th);
    g_running[slot]++;
  }
}

/* ------------------------------------------------------------ public API */

void
dl_set_baidu_cookie(const char *cookie) {
  pthread_mutex_lock(&g_lock);
  if(cookie && *cookie) {
    /* No Referer. A baidu CDN link is not tied to a page, but it is tied to the
     * netdisk UA - which task_ua() supplies per request - and to this cookie. */
    snprintf(g_hdr_bd, sizeof(g_hdr_bd), "Cookie: %s\r\n", cookie);
  } else {
    g_hdr_bd[0] = 0;
  }
  /* Login arriving is an event the queue can act on: every baidu task that was
   * held back for want of a session starts here. Logging out does nothing -
   * pump skips them again on its own. */
  pump_locked();
  pthread_mutex_unlock(&g_lock);
}

void
dl_set_cookie(const char *cookie) {
  pthread_mutex_lock(&g_lock);
  if(cookie && *cookie) {
    snprintf(g_hdr, sizeof(g_hdr), "Referer: " QUARK_DL_REFERER "\r\n"
                                   "Cookie: %s\r\n",
             cookie);
  } else {
    g_hdr[0] = 0;
  }
  pthread_mutex_unlock(&g_lock);
}

int
dl_init(const char *data_dir) {
  const char *override;

  if(data_dir && *data_dir) {
    snprintf(g_data, sizeof(g_data), "%s", data_dir);
  }
  mkdirs(g_data);

  override = getenv("QDL_DEFAULT_DIR");
  if(override && override[0] == '/') {
    snprintf(g_dir, sizeof(g_dir), "%s", override);
  }
  load_settings();
  /* The folder itself, not only the setting: /data/homebrew/Quarkdownload can
   * hold hundreds of gigabytes of finished downloads, and pointing the new
   * default at a fresh empty directory would "lose" all of it from the queue's
   * point of view (load_queue marks a DONE task whose file is not there as
   * DL_MISSING, which is correct behaviour and a terrible first impression).
   *
   * rename() on one filesystem is atomic and moves nothing, so it has to run
   * before load_queue looks at those paths - and only when the user was
   * actually using the old default and the new name is still free. When both
   * exist, both are left alone: a folder someone has been downloading into for
   * weeks is not ours to merge. */
  if(!strcmp(g_dir, DL_DEFAULT_DIR)) {
    if(access(DL_PREV_DIR, F_OK) == 0 && access(DL_DEFAULT_DIR, F_OK) != 0) {
      if(rename(DL_PREV_DIR, DL_DEFAULT_DIR) == 0) {
        boot_trace("下载目录迁移 %s -> %s", DL_PREV_DIR, DL_DEFAULT_DIR);
      } else {
        boot_trace("下载目录迁移失败 %s：%s", DL_PREV_DIR, strerror(errno));
      }
    } else if(access(DL_PREV_DIR, F_OK) == 0) {
      boot_trace("%s 和 %s 都在，旧目录原样保留", DL_PREV_DIR, DL_DEFAULT_DIR);
    }
  }
  /* Write the result back once: that is what turns the legacy /data/homebrew
   * in an old settings file into the new default for good, instead of repeating
   * the migration on every boot. */
  save_settings();
  load_queue();
  if(mkdirs(g_dir) == 0 && !strcmp(g_dir, DL_DEFAULT_DIR)) {
    /* Our own folder, and one an earlier version created 0755 (mkdir minus the
     * umask). Fix it on boot so an upgrade does not leave the download folder
     * the only thing under /data/homebrew that other tools cannot write into.
     * Only the default path is touched: a directory the user typed is theirs. */
    chmod(g_dir, 0777);
  }

  pthread_mutex_lock(&g_lock);
  pump_locked();
  pthread_mutex_unlock(&g_lock);
  return 0;
}

const char *
dl_default_dir(void) {
  return g_dir;
}

int
dl_set_default_dir(const char *dir, char *err, size_t cap) {
  int why = 0;

  if(!dir || dir[0] != '/') {
    snprintf(err, cap, "目录必须是绝对路径");
    return -1;
  }
  if(mkdirs(dir) != 0) {
    snprintf(err, cap, "无法创建目录 %s: %s", dir, strerror(errno));
    return -1;
  }
  if(dir_writable(dir, &why)) {
    snprintf(err, cap, "目录不可写 %s: %s", dir, strerror(why));
    return -1;
  }
  /* The folder is the download target from now on, so make it as usable as the
   * rest of /data/homebrew: a 0755 directory left over from an earlier version
   * (or made by mkdir under the umask) blocks an FTP client from writing into
   * it. Best effort - a mount that has no permissions to change answers
   * EPERM and the download still works. */
  chmod(dir, 0777);
  pthread_mutex_lock(&g_lock);
  snprintf(g_dir, sizeof(g_dir), "%s", dir);
  save_settings();
  pthread_mutex_unlock(&g_lock);
  return 0;
}

int
dl_add(const char *url, const char *fid, const char *name, const char *dir,
       char *err, size_t cap) {
  /* The old inference, kept so every existing caller - including the CI steps
   * that grep for "dl_add(NULL, arr[i].fid" - carries on unchanged. A baidu
   * task cannot use it, because a baidu fs_id is a numeric string that looks
   * exactly like a quark fid. */
  return dl_add_src(url, fid, name, dir,
                    (fid && fid[0]) ? DL_SRC_DRIVE : DL_SRC_LINK, err, cap);
}

int
dl_add_src(const char *url, const char *fid, const char *name, const char *dir,
           int src, char *err, size_t cap) {
  char clean[512];
  dl_task *t = NULL;
  int i;
  int id;

  if(src != DL_SRC_BAIDU && src != DL_SRC_DRIVE && src != DL_SRC_LINK) {
    src = DL_SRC_LINK;
  }

  /* A baidu file arrives as its path in `fid` - the identity slot holds
   * whatever the source calls a file. Checked before anything else because a
   * baidu task with no path can never be minted, and one that got in would sit
   * in the queue failing at every start with "路径必须以 / 开头". */
  if(src == DL_SRC_BAIDU) {
    if(!fid || fid[0] != '/') {
      snprintf(err, cap, "百度文件必须带以 / 开头的完整路径");
      return -1;
    }
    if(strlen(fid) >= BD_PATH_MAX) {
      snprintf(err, cap, "路径太长：%u 字节，上限 %d", (unsigned)strlen(fid),
               BD_PATH_MAX - 1);
      return -1;
    }
  }

  /* A fid-queued task has no url up front: the link is minted at download time.
   * A plain pasted link has no fid and must be a full http(s) url. */
  if((!fid || !fid[0]) && (!url || !*url)) {
    snprintf(err, cap, "URL 为空");
    return -1;
  }
  if(!fid || !fid[0]) {
    if(strncmp(url, "http://", 7) && strncmp(url, "https://", 8)) {
      snprintf(err, cap, "只支持 http:// 或 https:// 链接");
      return -1;
    }
    /* Refused, not shortened. Everything after the '?' of a quark direct link
     * is part of its signature, so a link that does not fit the queue is a link
     * that would be rejected by the CDN with a message about credentials. Saying
     * so here costs one build and saves a round of 412. */
    if(strlen(url) >= QUARK_URL_MAX) {
      snprintf(err, cap, "URL 太长：%u 字节，上限 %d", (unsigned)strlen(url),
               QUARK_URL_MAX - 1);
      boot_trace("入队被拒：URL %u 字节超过上限 %d", (unsigned)strlen(url),
                 QUARK_URL_MAX - 1);
      return -1;
    }
  }
  if(name && *name) {
    sanitize_name(name, clean, sizeof(clean));
  } else {
    dl_guess_name(url ? url : "", clean, sizeof(clean));
  }

  /* The worker starts inside dl_add, so the directory has to exist first or
   * the first open() fails for a reason that has nothing to do with the URL. */
  {
    const char *target = (dir && dir[0] == '/') ? dir : g_dir;

    if(mkdirs(target) != 0) {
      snprintf(err, cap, "无法创建目录 %s: %s", target, strerror(errno));
      return -1;
    }
  }

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < g_count; i++) {
    dl_task *e = &g_task[i];
    int same;

    if(!e->id) {
      continue;
    }
    /* Two fid-queued tasks are the same file by fid; two pasted links are the
     * same by url. A fid and a pasted url never collide. The source is part of
     * the identity now: a quark fid and a baidu fs_id are both numeric strings,
     * so matching on the number alone would hand back the wrong task. */
    if(src == DL_SRC_BAIDU) {
      same = e->srcpath[0] && !strcmp(e->srcpath, fid);
    } else if(fid && fid[0]) {
      same = e->fid[0] && !strcmp(e->fid, fid) && task_src(e) == src;
    } else {
      same = !e->fid[0] && task_src(e) == src && !strcmp(e->url, url);
    }
    if(!same) {
      continue;
    }
    /* Already waiting or in flight: hand back the same task. Adding it twice
     * would only download the same bytes twice. */
    if(e->state == DL_QUEUED || (e->state == DL_RUNNING && !e->cancel)) {
      id = e->id;
      pthread_mutex_unlock(&g_lock);
      return id;
    }
    if(e->state == DL_RUNNING) {
      /* Canceled a moment ago and the worker has not noticed yet. Clearing the
       * flag lets it carry on instead of bouncing the user off with "it is
       * still there" for a task that is visibly stopping. */
      e->cancel = 0;
      id = e->id;
      pthread_mutex_unlock(&g_lock);
      return id;
    }
    /* Done, failed or canceled: "add this link again" means run it again, not
     * "there it is, still finished". The .part file, if one survived, is what
     * turns that into a resume instead of a restart; if the finished file is
     * still on disk dl_attempt reports it as already there and nothing is
     * transferred. */
    e->state = DL_QUEUED;
    e->cancel = 0;
    e->attempts = 0;
    e->done = 0;
    e->err[0] = 0;
    e->src = src;
    if(src == DL_SRC_BAIDU) {
      snprintf(e->srcpath, sizeof(e->srcpath), "%s", fid);
      e->fid[0] = 0;
      e->url[0] = 0; /* stale link: it will be re-minted */
    } else if(fid && fid[0]) {
      snprintf(e->fid, sizeof(e->fid), "%s", fid);
      e->srcpath[0] = 0;
      e->url[0] = 0; /* stale link: it will be re-minted */
    }
    if(name && *name) {
      snprintf(e->name, sizeof(e->name), "%s", clean);
    }
    if(dir && dir[0] == '/') {
      snprintf(e->dir, sizeof(e->dir), "%s", dir);
    }
    id = e->id;
    pump_locked();
    save_locked();
    pthread_mutex_unlock(&g_lock);
    return id;
  }
  for(i = 0; i < g_count; i++) {
    if(!g_task[i].id) {
      t = &g_task[i];
      break;
    }
  }
  if(!t) {
    if(g_count >= DL_MAX) {
      pthread_mutex_unlock(&g_lock);
      snprintf(err, cap, "队列已满（最多 %d 个）", DL_MAX);
      return -1;
    }
    t = &g_task[g_count++];
  }
  memset(t, 0, sizeof(*t));
  t->id = g_next_id++;
  t->state = DL_QUEUED;
  t->src = src;
  if(src == DL_SRC_BAIDU) {
    snprintf(t->srcpath, sizeof(t->srcpath), "%s", fid);
  } else if(fid && fid[0]) {
    snprintf(t->fid, sizeof(t->fid), "%s", fid);
  } else {
    snprintf(t->url, sizeof(t->url), "%s", url);
  }
  snprintf(t->name, sizeof(t->name), "%s", clean);
  if(dir && dir[0] == '/') {
    snprintf(t->dir, sizeof(t->dir), "%s", dir);
  } else {
    snprintf(t->dir, sizeof(t->dir), "%s", g_dir);
  }
  id = t->id;
  pump_locked();
  save_locked();
  pthread_mutex_unlock(&g_lock);
  return id;
}

/* Does this task belong to the selection the caller asked for? One id means one
 * task and the source is ignored; a bulk call (id < 0) means every task in
 * `src`, and DL_SRC_ALL means the whole queue. Every bulk loop below goes
 * through this so "全部暂停 on this page" cannot leak into the other page. */
static int
in_scope(const dl_task *t, int id, int src) {
  if(!t->id) {
    return 0;
  }
  if(id >= 0) {
    return t->id == id;
  }
  return src == DL_SRC_ALL || task_src(t) == src;
}

int
dl_pause(int id, int src) {
  int i;
  int n = 0;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < g_count; i++) {
    dl_task *t = &g_task[i];

    if(!in_scope(t, id, src)) {
      continue;
    }
    if(t->state == DL_QUEUED) {
      t->state = DL_PAUSED;
      if(!t->err[0]) {
        snprintf(t->err, sizeof(t->err), "已暂停");
      }
      n++;
    } else if(t->state == DL_RUNNING) {
      /* Ask the worker to stop, but keep the bytes: pause, not cancel. The
       * pause flag is what makes the worker land on DL_PAUSED rather than
       * DL_CANCELED, and cancel is the abort hook the HTTP layer watches.
       * If a cancel is already in flight it wins: do not turn it back into a
       * pause that would leave the .part behind. */
      if(t->cancel) {
        continue;
      }
      t->pause = 1;
      t->cancel = 1;
      n++;
    }
  }
  save_locked();
  pthread_mutex_unlock(&g_lock);
  return n;
}

int
dl_resume(int id, int src) {
  int i;
  int n = 0;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < g_count; i++) {
    dl_task *t = &g_task[i];

    if(!in_scope(t, id, src)) {
      continue;
    }
    if(t->state == DL_PAUSED) {
      t->state = DL_QUEUED;
      t->pause = 0;
      t->cancel = 0;
      t->err[0] = 0;
      n++;
    }
  }
  if(n) {
    pump_locked();
  }
  save_locked();
  pthread_mutex_unlock(&g_lock);
  return n;
}

int
dl_cancel(int id, int src) {
  int i;
  int n = 0;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < g_count; i++) {
    dl_task *t = &g_task[i];

    if(!in_scope(t, id, src)) {
      continue;
    }
    /* A bulk cancel is about the work left to do. Marking finished tasks as
     * canceled would rewrite history nobody asked to change, and inflated the
     * count the page reports back. */
    if(id < 0 && t->state != DL_QUEUED && t->state != DL_RUNNING &&
       t->state != DL_PAUSED) {
      continue;
    }
    if(t->state == DL_RUNNING) {
      /* Only flag the worker. It still owns the .part descriptor and may be
       * between open() and the first write, so deleting here races it: the
       * worker creates or re-saves the file after the unlink and the task ends
       * as "已取消" with both .part and .part.map still on disk. The worker
       * closes the descriptor, sees cancel, and deletes both itself.
       * Clearing pause makes cancel win if the user paused a moment earlier. */
      t->pause = 0;
      t->cancel = 1;
    } else {
      t->cancel = 1;
      if(t->state == DL_QUEUED || t->state == DL_PAUSED) {
        t->state = DL_CANCELED;
        snprintf(t->err, sizeof(t->err), "已取消");
      }
      /* No worker is writing for a queued, paused, failed or finished task.
       * An explicit cancel of a failed task drops its retry point on purpose;
       * bulk cancel never gets here for finished work (filtered above). */
      drop_partials(t);
    }
    n++;
  }
  save_locked();
  pthread_mutex_unlock(&g_lock);
  return n;
}

int
dl_retry(int id) {
  int i;
  int n = 0;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < g_count; i++) {
    dl_task *t = &g_task[i];

    if(!t->id || (id >= 0 && t->id != id)) {
      continue;
    }
    if(t->state == DL_QUEUED || t->state == DL_RUNNING) {
      continue;
    }
    t->state = DL_QUEUED;
    t->cancel = 0;
    t->attempts = 0;
    t->done = 0;
    t->err[0] = 0;
    n++;
  }
  if(n) {
    pump_locked();
  }
  save_locked();
  pthread_mutex_unlock(&g_lock);
  return n;
}

/* A drive task is queued by fid, a pasted link has no fid to fetch a link for.
 * That is the whole difference, and it survives a restart because fid is
 * persisted with the task. */
/* Which surface queued a task.
 *
 * A task restored from a queue file written before 0.13 has src 0 and is
 * classified the way every earlier version did it: a stored fid means the
 * drive, a bare URL means a pasted link. A baidu task always carries an
 * explicit source, because its fs_id is a numeric string that would otherwise
 * be read as a quark fid - the collision this field exists to prevent. */
static int
task_src(const dl_task *t) {
  if(t->src == DL_SRC_BAIDU || t->src == DL_SRC_DRIVE ||
     t->src == DL_SRC_LINK) {
    return t->src;
  }
  return t->fid[0] ? DL_SRC_DRIVE : DL_SRC_LINK;
}

/* The UA this task's requests have to present, or NULL when it needs none.
 *
 * A quark file gets the client UA; a baidu file gets "netdisk"; a pasted link
 * gets nothing unless it points at a quark host, which is how a manually pasted
 * quark direct link has always been handled and must keep being handled. The
 * two values are not interchangeable - a baidu link handed the quark UA, or the
 * other way round, is answered 403 with nothing in the body to explain it. */
static const char *
task_ua(const dl_task *t) {
  switch(task_src(t)) {
    case DL_SRC_BAIDU:
      return BD_DL_UA;
    case DL_SRC_DRIVE:
      return QUARK_DL_UA;
    default:
      return quark_host(t->url) ? QUARK_DL_UA : NULL;
  }
}

int
dl_clear_finished(int src) {
  int i;
  int n = 0;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < g_count; i++) {
    dl_task *t = &g_task[i];

    if(!t->id || (src != DL_SRC_ALL && task_src(t) != src)) {
      continue;
    }
    if(t->state == DL_DONE || t->state == DL_FAILED || t->state == DL_CANCELED ||
       t->state == DL_MISSING) {
      t->id = 0;
      n++;
    }
  }
  save_locked();
  pthread_mutex_unlock(&g_lock);
  return n;
}

int
dl_running(int src) {
  int n;

  pthread_mutex_lock(&g_lock);
  if(src >= DL_SRC_DRIVE && src <= DL_SRC_BAIDU) {
    n = g_running[src - 1];
  } else {
    n = g_running[0] + g_running[1] + g_running[2];
  }
  pthread_mutex_unlock(&g_lock);
  return n;
}

int
dl_limit(int src) {
  int n;
  int slot = (src >= DL_SRC_DRIVE && src <= DL_SRC_BAIDU) ? src - 1 : 0;

  pthread_mutex_lock(&g_lock);
  n = g_limit[slot];
  pthread_mutex_unlock(&g_lock);
  return n;
}

int
dl_set_limit(int src, int n) {
  int slot = (src >= DL_SRC_DRIVE && src <= DL_SRC_BAIDU) ? src - 1 : 0;
  int before;
  int changed = 0;

  pthread_mutex_lock(&g_lock);
  before = g_limit[slot];
  set_limit_value(slot, n);
  if(g_limit[slot] != before) {
    changed = 1;
  }
  if(changed && g_limit[slot] > g_running[slot]) {
    /* More slots just opened in this budget; start whatever is waiting in it. */
    pump_locked();
  }
  if(changed) {
    /* Saved under the lock on purpose: the file is a few dozen bytes, and a
     * copy of g_dir taken outside it could catch a directory change halfway
     * through. */
    save_settings();
  }
  n = g_limit[slot];
  pthread_mutex_unlock(&g_lock);
  return n;
}

int
dl_count(void) {
  int i;
  int n = 0;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < g_count; i++) {
    if(g_task[i].id) {
      n++;
    }
  }
  pthread_mutex_unlock(&g_lock);
  return n;
}

static const char *
state_name(int state) {
  switch(state) {
    case DL_QUEUED: return "queued";
    case DL_RUNNING: return "running";
    case DL_DONE: return "done";
    case DL_FAILED: return "failed";
    case DL_CANCELED: return "canceled";
    case DL_MISSING: return "missing";
    case DL_PAUSED: return "paused";
    default: return "unknown";
  }
}

int
dl_json(char *out, size_t cap) {
  size_t used = 0;
  int i;
  int first = 1;

  if(app(out, cap, &used, "{\"dir\":") < 0 ||
     jstr(out, cap, &used, g_dir) < 0 ||
     app(out, cap, &used,
         ",\"limit_drive\":%d,\"limit_link\":%d,\"limit_baidu\":%d,"
         "\"running_drive\":%d,\"running_link\":%d,\"running_baidu\":%d,"
         "\"tasks\":[",
         g_limit[0], g_limit[1], g_limit[2], g_running[0], g_running[1],
         g_running[2]) < 0) {
    return -1;
  }
  pthread_mutex_lock(&g_lock);
  for(i = 0; i < g_count; i++) {
    dl_task *t = &g_task[i];
    int exists = -1;

    if(!t->id) {
      continue;
    }
    if(!first && app(out, cap, &used, ",") < 0) {
      pthread_mutex_unlock(&g_lock);
      return -1;
    }
    first = 0;
    /* Only a finished task gets asked about its file; the answer is what the
     * page uses to decide between "已完成" and "重新下载". A task that already
     * knows its file is gone reports false without another stat. */
    if(t->state == DL_DONE || t->state == DL_MISSING) {
      char full[1024];
      struct stat st;

      exists = (path_join(full, sizeof(full), t->dir, t->name, "") == 0 &&
                stat(full, &st) == 0 && st.st_size > 0)
                 ? 1
                 : 0;
    }
    /* Speed is the byte delta since the last snapshot, over the elapsed
     * milliseconds - a running average over the poll interval (2s). Only a
     * running task has one; anything else reports 0. The first sample has no
     * baseline, so it seeds the counters and reports 0 rather than a huge
     * number from a clock that just started. */
    {
      long long speed = 0;
      long long now = now_ms();

      if(t->state == DL_RUNNING) {
        if(t->sample_ms && now > t->sample_ms) {
          long long delta = t->done - t->sample_done;

          if(delta > 0) {
            speed = delta * 1000LL / (now - t->sample_ms);
          }
        }
        t->sample_done = t->done;
        t->sample_ms = now;
      }
      if(app(out, cap, &used,
             "{\"id\":%d,\"state\":\"%s\",\"src\":\"%s\",\"attempts\":%d,"
             "\"done\":%lld,\"total\":%lld,\"speed\":%lld,\"exists\":%s,"
             "\"name\":",
             t->id, state_name(t->state),
             task_src(t) == DL_SRC_DRIVE   ? "drive"
             : task_src(t) == DL_SRC_BAIDU ? "baidu"
                                           : "link",
             t->attempts,
             t->done, t->total,
             speed, exists < 0 ? "null" : (exists ? "true" : "false")) < 0 ||
         jstr(out, cap, &used, t->name) < 0 ||
         app(out, cap, &used, ",\"dir\":") < 0 ||
         jstr(out, cap, &used, t->dir) < 0 ||
         app(out, cap, &used, ",\"url\":") < 0 ||
         jstr(out, cap, &used, t->url) < 0 ||
         app(out, cap, &used, ",\"err\":") < 0 ||
         jstr(out, cap, &used, t->err) < 0 ||
         app(out, cap, &used, "}") < 0) {
        pthread_mutex_unlock(&g_lock);
        return -1;
      }
    }
  }
  pthread_mutex_unlock(&g_lock);
  return app(out, cap, &used, "]}");
}

void
dl_shutdown(void) {
  int i;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < g_count; i++) {
    if(g_task[i].id && g_task[i].state == DL_RUNNING) {
      g_task[i].cancel = 1;
    }
  }
  save_locked();
  pthread_mutex_unlock(&g_lock);
  /* Workers notice the flag between reads and leave within a read timeout. */
  for(i = 0; i < 20; i++) {
    if(!dl_running(DL_SRC_ALL)) {
      break;
    }
    usleep(100 * 1000);
  }
}

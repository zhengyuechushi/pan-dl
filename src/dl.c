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

#include <dirent.h>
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

#include "arcsplit.h"
#include "boot.h"
#include "baidu.h"
#include "httpc.h"
#include "inst.h"
#include "power.h"
#include "quark.h"
#include "rarstream.h"
#include "storage.h"
#include "wfmhelper.h"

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
  /* 0.15.0 省空间边下边装：本次成功没有保留安装包（分块已删/正由 PS5 读完），
   * 不写进 downloads.txt，只用于 dl_worker 落状态（DL_INSTALLED）。 */
  int notkept;
  /* 压缩包压缩模式解压完成后，若流式安装已被 PS5 放弃（如 120 秒尾块超时），
   * 或「下载完成后安装」压缩包流程解压出最大 pkg，记录完整 PKG 绝对路径，
   * 由 dl_worker 自动转本地安装。仅本次运行内存使用，不写 downloads.txt。 */
  char fallback_pkg[1024];
  /* 0.17.3：本次下载是「下载完成后安装」压缩包流程（.rar/.zip），普通下载成功
   * 后还需在 worker 里本地解压、删原包并安装最大 pkg。 */
  int archive_after;
  /* fallback_pkg 来自 inst_after 压缩包流程（区别于流式安装超时回退），只影响
   * worker 的提示文案。 */
  int fallback_is_after;
  /* 0.17.6 wfm-7zip-helper：压缩包密码与覆盖确认状态。全部只在内存中，
   * 不写 downloads.txt、不写 boot.log；发送给 helper 的请求缓冲也会清零。 */
  int need_pwd;        /* 暂停等待用户输入压缩包密码 */
  int need_overwrite;  /* 暂停等待用户确认覆盖解压目录中同名文件 */
  char pwd[257];       /* 用户输入的压缩包密码（用后/结束时清零） */
  int overwrite;       /* 用户已确认覆盖 */
  int arc_needs_helper;/* 预检判定必须由 helper 解压（加密/内置不支持） */
  char arc_pkg_rel[384]; /* 预检最大 pkg 的包内相对路径（helper 解压后核对） */
  long long arc_pkg_size; /* 预检最大 pkg 的解压字节数 */
  /* 0.21.0 单卷存储模式压缩包：pkg 在包内连续存放（m0、未加密、非固实）。
   * arc_store_direct 表示本次不走 helper 解压，而是先完整下载再按
   * arc_data_off 偏移映射安装包内 pkg；0.22.0 起安装方式为自动选择且压缩包
   * 够大并支持 Range 时改走边下边装（dl_archive_store_stream）。仅内存。 */
  int arc_store_direct;
  long long arc_data_off;
  /* 0.17.8 分卷压缩包：arc_split 表示属于同一组分卷；arc_split_ready 表示本卷
   * 已下载完成（最后一卷完成时在队首卷解压）；只在内存，不写 downloads.txt。 */
  int arc_split;
  int arc_split_ready;
  /* 0.17.9：运行中的分卷成员被另一卷的密码提交恢复时置位；worker 落到
   * 暂停分支后看到它且密码已齐则直接回队列继续下载。仅内存。 */
  int arc_split_resume;
  /* 0.19.0 待机守卫：standby_pause 表示本次暂停由待机触发（唤醒后自动恢复）；
   * standby_reextract 表示待机打断了压缩包解压，恢复时自动允许覆盖半成品
   * 从头重解。仅内存，不写 downloads.txt。 */
  int standby_pause;
  int standby_reextract;
  /* 0.24.0 解压进度（仅内存，/api/dl/list 输出给页面）：arc_extracting=1 表示
   * 本任务正在解压（helper 或内置回退），arc_ex_total=0 表示总量未知；helper
   * 的 PROGRESS 事件与内置解压的条目回调都写入这两个字节数。 */
  int arc_extracting;
  long long arc_ex_done;
  long long arc_ex_total;
  /* 0.30.2：下载字节已全部完成、后面还有解压/安装等收尾（仅内存，/api/dl/list
   * 输出 dl_done 给页面）。为 1 时页面把这个任务行按“已完成”显示，解压/安装
   * 进度仍看队列下方的提示。不参与调度与持久化；重新排队或落到暂停/失败/取消
   * 时清 0。 */
  int dl_finished;
  /* 0.24.0 分卷组峰值空间预检：本卷所在组已检查过（仅内存；空间不足暂停整组
   * 时清掉，恢复后重新检查）。arc_space_pause 标记本任务是因空间不足被整组
   * 暂停的，恢复任意一卷时据此把同组一卷带回队列。 */
  int arc_space_checked;
  int arc_space_pause;
  /* 0.25.0 分卷边下边解：峰值空间预检逐卷探测到的本卷远端总大小（7z 流式
   * 解压需要 1..N 全部卷大小拼虚拟卷；仅内存）。 */
  long long arc_vol_size;
  /* 0.24.0 自动安装门禁：只自动安装基本游戏本体（pkg 类型 game，按 ps5upload
   * pkg_info_kind 判定）。补丁/更新包、DLC、应用、其它与无法识别的包一律跳过
   * 自动安装（未解压的按普通文件保留原压缩包；压缩包已解压成功的在状态落盘
   * 后删除原压缩包/分卷、保留解压出的 pkg 及产物）；基本游戏已安装也跳过。
   * inst_skip=1 表示已明确跳过（inst_skip_why 存原因，如「非游戏本体（补丁包）」
   * 或「游戏已安装（TITLE_ID）」）；inst_no_stream=1 表示预检读不到 pkg 类型，
   * 本次不发起边下边装/省空间分块，等下载完成后本地判定再决定是否安装。仅内存。 */
  int inst_skip;
  int inst_no_stream;
  char inst_skip_why[48];
  /* 0.29.0 夸克低速自动换链续传（仅内存，dl_attempt 开头清零）：记录本次下载
   * 尝试里换链的次数、窗口起点、上次换链时刻、连续无效次数、停用截止与
   * 换链前均速；q_peak_bps 是本次尝试见过的最高 10 秒均速（相对阈值用）。 */
  int q_relink_n;
  long long q_relink_ws;
  long long q_relink_ts;
  int q_relink_bad;
  long long q_relink_off;
  long long q_relink_prev_bps;
  long long q_peak_bps;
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
/* 0.18.2 百度单文件分片连接数（settings.txt 的 bd_conns=，默认 8、范围 1–16）。 */
static int g_bd_conns = SEG_CONNS_BD;
/* 0.31.6 夸克（drive）与直链（link）单文件分片连接数，与百度同规则：
 * settings.txt 的 q_conns= / link_conns=，默认 8（SEG_CONNS）、范围 1–16。 */
static int g_q_conns = SEG_CONNS;
static int g_link_conns = SEG_CONNS;
/* 0.22.0 安装方式：自动选择（stream）与先下后装（inst_after）二选一，也可
 * 都不选；两者都不选时不自动安装，省空间隐藏且不生效（设置入口会清掉 trim）。
 * 勾选任意一项即开启自动安装。0.24.2 起首次使用（没有 settings.txt）默认
 * 同时勾选自动选择与省空间；已有 settings.txt 按文件里的值沿用。 */
static int g_stream_install = 1;   /* 自动选择（默认）：pkg/存储包边下边装 */
static int g_trim_install = 1;     /* 省空间：安装后删原文件（0.24.2 起首次使用默认开） */
static int g_inst_after = 0;       /* 先下后装：pkg/存储包完整下载后再装 */
static int g_next_id = 1;

/* 两个安装方式都没选时不自动安装（压缩包也不解压）。 */
static int
auto_install_on(void) {
  return g_stream_install || g_inst_after;
}

/* 自动选择：pkg 与单卷存储模式压缩包走边下边装；勾选先下后装时走完整下载。 */
static int
auto_stream_on(void) {
  return g_stream_install && !g_inst_after;
}

/* 0.29.0 夸克低速自动换链续传（settings.txt 的 q_relink=，默认开）：夸克 CDN
 * 按签名直链限速时，同一次分段下载内的 8 条连接共用一条直链，除非失败否则
 * 不换链；这里在分片层加一个低速监测，持续低速就换一条新直链、带着同一张
 * 分片位图重入续传（和百度 403/412 的换链重入同一条路）。保护阈值：预热 20
 * 秒内不判断；10 秒滑动窗口均速 < 300 KB/s、或峰值 ≥ 1 MB/s 且当前 < 峰值
 * 25%，连续 20 秒才算低速；每任务两次换链间隔 ≥ 60 秒、30 分钟最多 6 次、
 * 连续 2 次无效停 10 分钟；全局两次换链至少隔 10 秒，避免多任务同时刷接口。 */
#define SEG_RELINK (-7)                 /* 分段结果：需要换链后重入续传 */
#define QRL_TICK_MS 1000
#define QRL_WARM_MS 20000LL
#define QRL_WIN_MS 10000LL
#define QRL_LOW_MS 20000LL
#define QRL_GOOD_MS 10000LL
#define QRL_GAP_MS 60000LL
#define QRL_GLOBAL_MS 10000LL
#define QRL_OFF_MS (10LL * 60LL * 1000LL)
#define QRL_WIN_SPAN_MS (30LL * 60LL * 1000LL)
#define QRL_LOW_ABS_BPS (300LL * 1024LL)
#define QRL_PEAK_HI_BPS (1024LL * 1024LL)
#define QRL_MAX_WIN 6
#define QRL_BAD_MAX 2
static int g_q_relink = 1;
static pthread_mutex_t g_qrel_lock = PTHREAD_MUTEX_INITIALIZER;
static long long g_qrel_last_ms; /* 全局上次换链时刻（单调毫秒） */

/* 0.19.0 待机休眠模式：0 关闭 / 1 自动（默认自动）/ 2 永不休眠、守卫静默标志，
 * 以及由待机守卫暂停、等待唤醒后自动恢复的任务 id 名单（仅内存）。 */
static int g_standby_mode = 1;
static int g_standby_quiet;
static int g_standby_ids[DL_MAX];
static int g_standby_n;
/* 0.17.8：正在解压一整个分卷组的任务 id（0=没有）。分卷组成员各自下载，
 * 全部下载完成的任务通过它选举唯一一个执行 helper 解压。 */
static int g_arc_split_busy;
/* 0.30.1：批量入队期间 >0，pump_locked 暂不启动任务（见 dl_batch_begin）。 */
static int g_pump_hold;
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
 * refused with 403/412 before giving up on the multi-connection pool for this attempt.
 * The worker still has its own 6-attempt budget on top. */
#define BD_SEG_REFRESH 3

static void pump_locked(void);
static void save_locked(void);
static int task_src(const dl_task *t);
static int task_conns(const dl_task *t);
static const char *task_ua(const dl_task *t);
static void hdr_snapshot_for(const dl_task *t, char *out, size_t cap);
static int dl_segmented(dl_task *t, int fd, long long disk, long long total,
                        int conns, int trim, const char *tdir,
                        const char *map_name, long long map_base,
                        long long map_pkg);
static int dl_archive_after_attempt(dl_task *t, int fd, long long have,
                                    long long total, int can_range,
                                    const char *hdrs, const char *ua,
                                    const char *part, const char *final);
static void post_inst_watch_start(int task_id, const char *full,
                                  const char *name, int kind);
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
  char io[1024];
  size_t i;
  size_t n;

  path = storage_io(path, io, sizeof(io));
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
  char io[1024];

  if(statfs(storage_io(dir, io, sizeof(io)), &sfs) != 0) {
    return -1;
  }
  return (long long)sfs.f_bavail * (long long)sfs.f_bsize;
}

static int
path_join(char *out, size_t cap, const char *dir, const char *name,
          const char *suffix) {
  char io[1024];
  int n = snprintf(out, cap, "%s/%s%s",
                   storage_io(dir, io, sizeof(io)), name,
                   suffix ? suffix : "");

  return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

/* Can a download actually be written into this directory?
 *
 * Not `access(..., W_OK)`. On this console's /data mount that call answers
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

/* 0.18.2 单文件连接数：与并发上限一样只做 1–16 的钳制，不在这里加锁或存盘
 * （load_settings 在队列可用前调用，dl_set_*_conns 持有 g_lock 时调用）。
 * 0.31.6 起百度 / 夸克 / 直链三个来源共用这一个钳制函数。 */
static void
set_conns_value(int *dst, int n) {
  if(n < 1) {
    n = 1;
  }
  if(n > DL_CONNS_MAX) {
    n = DL_CONNS_MAX;
  }
  *dst = n;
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
    } else if(!strncmp(line, "stream=", 7)) {
      g_stream_install = atoi(line + 7) ? 1 : 0;
    } else if(!strncmp(line, "trim=", 5)) {
      g_trim_install = atoi(line + 5) ? 1 : 0;
    } else if(!strncmp(line, "inst_after=", 11)) {
      g_inst_after = atoi(line + 11) ? 1 : 0;
    } else if(!strncmp(line, "bd_conns=", 9)) {
      set_conns_value(&g_bd_conns, atoi(line + 9));
    } else if(!strncmp(line, "q_conns=", 8)) {
      /* 0.31.6 夸克单文件连接数；旧配置没有此行时保持默认 8。 */
      set_conns_value(&g_q_conns, atoi(line + 8));
    } else if(!strncmp(line, "link_conns=", 11)) {
      /* 0.31.6 直链单文件连接数；旧配置没有此行时保持默认 8。 */
      set_conns_value(&g_link_conns, atoi(line + 11));
    } else if(!strncmp(line, "standby=", 8)) {
      /* 0.22.2 待机休眠模式：0 关闭 / 1 自动 / 2 永不休眠。旧配置只有 0/1，
       * 没有这一行时默认自动。 */
      int v = atoi(line + 8);

      g_standby_mode = v == 2 ? 2 : (v == 1 ? 1 : 0);
    } else if(!strncmp(line, "q_relink=", 9)) {
      /* 0.29.0 夸克低速自动换链续传开关，旧配置没有此行时默认开。 */
      g_q_relink = atoi(line + 9) ? 1 : 0;
    }
  }
  fclose(f);
  /* 0.22.0 安装方式：自动选择（stream）与先下后装（inst_after）只能有一个；
   * 旧配置两项同时为 1 时按原先实际生效的先下后装。两者都没选时省空间隐藏
   * 且不生效，一并清掉。 */
  if(g_inst_after) {
    g_stream_install = 0;
  }
  if(!g_stream_install && !g_inst_after) {
    g_trim_install = 0;
  }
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
  fprintf(f,
          "dir=%s\nlimit_drive=%d\nlimit_link=%d\nlimit_baidu=%d\n"
          "stream=%d\ntrim=%d\ninst_after=%d\nbd_conns=%d\nstandby=%d\n"
          "q_relink=%d\nq_conns=%d\nlink_conns=%d\n",
          g_dir, g_limit[0], g_limit[1], g_limit[2], g_stream_install,
          g_trim_install, g_inst_after, g_bd_conns, g_standby_mode,
          g_q_relink, g_q_conns, g_link_conns);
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

/* ------------------------------------------- 0.15.0 省空间：回读现取参数
 *
 * 回环源按块删掉 PS5 读过的分块后，PS5 万一回头读旧位置，就要按 Range 从
 * 网盘现取那一小段（不落盘，直接进 MHD 缓冲区）。取数需要当前直链、UA 和
 * 请求头，它们只在下载线程手里，所以分片下载开始时在这里存一份快照。
 * 用独立的锁，不和队列锁 g_lock 嵌套：inst.c 会在持有自己锁的时候调
 * dl_trim_release，而回环线程调 dl_trim_refetch，两边不能互等。 */
static pthread_mutex_t g_tref_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_tref_on;
static int g_tref_task;
static char g_tref_url[QUARK_URL_MAX];
static char g_tref_hdrs[QUARK_COOKIE_MAX + 96];
static char g_tref_ua[32];

static void
dl_trim_arm(int task_id, const char *url, const char *hdrs, const char *ua) {
  pthread_mutex_lock(&g_tref_lock);
  g_tref_on = task_id > 0 && url && url[0];
  g_tref_task = task_id;
  snprintf(g_tref_url, sizeof(g_tref_url), "%s", url ? url : "");
  snprintf(g_tref_hdrs, sizeof(g_tref_hdrs), "%s", hdrs ? hdrs : "");
  snprintf(g_tref_ua, sizeof(g_tref_ua), "%s", ua ? ua : "");
  pthread_mutex_unlock(&g_tref_lock);
}

typedef struct {
  char *buf;
  long long cap;
  long long got;
} tref_sink;

static int
tref_write(void *ctx, const void *data, size_t len) {
  tref_sink *s = (tref_sink *)ctx;

  if(!s || !data || s->got >= s->cap) {
    return 1;
  }
  if((long long)len > s->cap - s->got) {
    len = (size_t)(s->cap - s->got);
  }
  memcpy(s->buf + s->got, data, len);
  s->got += (long long)len;
  return s->got >= s->cap ? 1 : 0;
}

static int dl_trim_rearm(int task_id);

static int
dl_trim_refetch_once(int task_id, long long off, long long len, void *buf,
                     long long *got, char *err, size_t cap) {
  char *url = NULL;
  char *hdrs = NULL;
  char ua[32];
  volatile int stop = 0;
  http_result *res = NULL;
  http_req req;
  tref_sink sink;
  int on = 0;
  int rc = -1;

  if(got) {
    *got = 0;
  }
  if(err && cap) {
    err[0] = 0;
  }
  if(task_id <= 0 || !buf || len <= 0) {
    snprintf(err, cap, "回读参数无效");
    return -1;
  }
  url = (char *)malloc(QUARK_URL_MAX);
  hdrs = (char *)malloc(QUARK_COOKIE_MAX + 96);
  res = (http_result *)calloc(1, sizeof(*res));
  if(!url || !hdrs || !res) {
    free(url);
    free(hdrs);
    free(res);
    snprintf(err, cap, "内存不足");
    return -1;
  }
  ua[0] = 0;
  pthread_mutex_lock(&g_tref_lock);
  if(g_tref_on && g_tref_task == task_id) {
    on = 1;
    snprintf(url, QUARK_URL_MAX, "%s", g_tref_url);
    snprintf(hdrs, QUARK_COOKIE_MAX + 96, "%s", g_tref_hdrs);
    snprintf(ua, sizeof(ua), "%s", g_tref_ua);
  }
  pthread_mutex_unlock(&g_tref_lock);
  if(!on) {
    snprintf(err, cap, "没有可用的直链快照");
    goto done;
  }
  memset(&req, 0, sizeof(req));
  memset(&sink, 0, sizeof(sink));
  sink.buf = (char *)buf;
  sink.cap = len;
  req.url = url;
  req.range_from = off;
  req.range_end = off + len - 1;
  req.write = tref_write;
  req.write_ctx = &sink;
  req.abort = &stop;
  req.timeout_ms = 15000;
  if(ua[0]) {
    req.user_agent = ua;
    if(hdrs[0]) {
      req.extra_headers = hdrs;
    }
  }
  (void)http_perform(&req, res);
  if((res->status == 206 || (res->status == 200 && off == 0)) &&
     sink.got > 0) {
    if(got) {
      *got = sink.got;
    }
    rc = 0;
  } else {
    snprintf(err, cap, "HTTP %d%s%s", res->status, res->err[0] ? " " : "",
             res->err);
    rc = -1;
  }
done:
  free(url);
  free(hdrs);
  free(res);
  return rc;
}

int
dl_trim_refetch(int task_id, long long off, long long len, void *buf,
                long long *got, char *err, size_t cap) {
  int rc = dl_trim_refetch_once(task_id, off, len, buf, got, err, cap);

  if(rc != 0 && task_id > 0 && dl_trim_rearm(task_id) == 0) {
    /* 直链过期或 403/412 被拒：重新取链刷新快照后再试一次。 */
    int rc2 = dl_trim_refetch_once(task_id, off, len, buf, got, err, cap);

    if(rc2 == 0) {
      return 0;
    }
  }
  return rc;
}

void
dl_trim_release(int task_id) {
  pthread_mutex_lock(&g_tref_lock);
  if(task_id <= 0 || g_tref_task == task_id) {
    g_tref_on = 0;
    g_tref_url[0] = 0;
    g_tref_hdrs[0] = 0;
  }
  pthread_mutex_unlock(&g_tref_lock);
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
  int next;             /* next entry in order[] to claim, guarded by lock */
  int *order;           /* range claim order; streaming install puts the tail first */
  int order_n;
  unsigned char *claimed; /* 1: a worker owns this range (in flight or done) */
  int stream;           /* 1: the installer is reading this .part via loopback */
  /* 存储（无压缩）RAR 内 pkg 映射：.part 里偏移为 RAR 坐标，回环源暴露给 PS5
   * 的坐标是 [0, map_pkg)，对应 .part 内 [map_base, map_base + map_pkg)。
   * map_pkg == 0 表示普通 pkg 分片（无映射）。 */
  long long map_base;
  long long map_pkg;
  char map_pkg_name[256];
  /* 0.15.0 省空间：数据写到 tdir/c%05d 的 64 MiB 分块文件里，按范围 pwrite，
   * 不再用单个预分配的 .part；PS5 读完的块由 inst.c 删除。 */
  int trim;
  char tdir[1024];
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
  /* 0.29.0 低速自动换链监测线程：仅夸克任务挂，pool 结果置 SEG_RELINK 后退出。 */
  pthread_t mon;
  volatile int mon_stop;
};


typedef struct {
  dl_task *t;          /* owning task, for done/cancel and the shared .part fd */
  int fd;              /* shared, open .part descriptor (pwrite is atomic-ish) */
  int idx;             /* which range of the file this is (0-based) */
  long long begin;     /* inclusive first byte of this range */
  long long end;       /* inclusive last byte of this range */
  long long offset;    /* next write offset within the range (== bytes written) */
  int cfd;             /* 省空间：当前分块文件的 fd（-1 未打开） */
  int ck;              /* cfd 对应的分块号 */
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
    ssize_t n;

    if(r->pool && r->pool->trim) {
      /* 省空间：一片 32 MiB 正好落在某个 64 MiB 分块里（两片一块），按绝对
       * 偏移找块号与块内偏移写进去。请求跨块时拆开写，保证通用。 */
      long long ch = 2 * SEG_BYTES;
      long long abs = r->begin + r->offset;
      int k = (int)(abs / ch);
      long long off = abs % ch;
      size_t take = len;
      char cpath[1100];

      if((long long)take > ch - off) {
        take = (size_t)(ch - off);
      }
      if(r->cfd < 0 || r->ck != k) {
        if(r->cfd >= 0) {
          close(r->cfd);
          r->cfd = -1;
        }
        snprintf(cpath, sizeof(cpath), "%s/c%05d", r->pool->tdir, k);
        r->cfd = open(cpath, O_RDWR | O_CREAT, 0777);
        if(r->cfd < 0) {
          return -1;
        }
        (void)fchmod(r->cfd, 0777);
        r->ck = k;
      }
      n = pwrite(r->cfd, p, take, (off_t)off);
      if(n < 0) {
        if(errno == EINTR) {
          continue;
        }
        return -1;
      }
      if(n == 0) {
        return -1;
      }
      p += n;
      len -= (size_t)n;
      r->offset += (long long)n;
      if(r->pool->stream && !r->t->cancel) {
        inst_stream_mark(r->t->id, r->begin + r->offset - (long long)n,
                         r->begin + r->offset);
      }
      __atomic_fetch_add(&r->t->done, (long long)n, __ATOMIC_RELAXED);
      continue;
    }
    n = pwrite(r->fd, p, len, (off_t)(r->begin + r->offset));
    if(n < 0) {
      if(errno == EINTR) {
        continue;
      }
      return -1;
    }
    p += n;
    len -= (size_t)n;
    r->offset += (long long)n;
    if(r->pool && r->pool->stream && !r->t->cancel) {
      /* 边下边装：告诉回环源这段字节已经连续写完，等数据的读请求可以拿了。
       * 每次 pwrite 后调用；mark 内部按 64 KiB 块置位，只有整块写完才置位。
       * RAR 存储映射时把写入区间平移到 pkg 坐标并截到 [0, map_pkg]。 */
      if(r->pool->map_pkg > 0) {
        long long lo = r->begin + r->offset - (long long)n - r->pool->map_base;
        long long hi = r->begin + r->offset - r->pool->map_base;

        if(lo < 0) {
          lo = 0;
        }
        if(hi > r->pool->map_pkg) {
          hi = r->pool->map_pkg;
        }
        if(hi > lo) {
          inst_stream_mark(r->t->id, lo, hi);
        }
      } else {
        inst_stream_mark(r->t->id, r->begin + r->offset - (long long)n,
                         r->begin + r->offset);
      }
    }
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

/* 0.29.0 夸克低速自动换链：看门狗线程。每 1 秒采样一次本任务已完成字节
 * （t->done 是原子累加），用最近 10 秒滑动窗口算均速；预热期（前 20 秒）内
 * 不判断。判定为低速（绝对 < 300 KB/s，或峰值 ≥ 1 MB/s 且当前 < 峰值 25%）
 * 并连续保持 20 秒后，在持有 pool->lock 且 pool 仍无结果时把 pool 结果置为
 * SEG_RELINK、abort 在飞分片：各 worker 在 seg_fetch 里被 abort_group 中止后
 * 记下片内偏移（pool->part），退出；dl_attempt / dl_run_trim /
 * dl_archive_store_stream 拿到 SEG_RELINK 后重新取链、带着同一张位图重入。
 * 换链后均速恢复到不再低速并保持 10 秒即清零连续无效计数并记一条日志。 */
static void *
seg_speed_mon(void *arg) {
  seg_pool *pool = (seg_pool *)arg;
  dl_task *t = pool->t;
  long long ht[16];
  long long hd[16];
  int hn = 0;
  int hh = 0;
  int i;
  long long t0 = now_ms();
  long long low_ms = 0;
  long long good_ms = 0;
  int eff_logged = 0;
  int cap_logged = 0;

  memset(ht, 0, sizeof(ht));
  memset(hd, 0, sizeof(hd));
  for(;;) {
    long long now;
    long long cur;
    long long bps = 0;
    int have_win = 0;
    int stop;
    int low;

    for(i = 0; i < 4; i++) {
      if(__atomic_load_n(&pool->mon_stop, __ATOMIC_RELAXED)) {
        return NULL;
      }
      usleep(250 * 1000);
    }
    if(__atomic_load_n(&pool->mon_stop, __ATOMIC_RELAXED)) {
      return NULL;
    }
    pthread_mutex_lock(&pool->lock);
    stop = pool->result != 0 || pool->cancelled != 0;
    pthread_mutex_unlock(&pool->lock);
    if(stop || t->cancel) {
      return NULL;
    }
    now = now_ms();
    cur = __atomic_load_n(&t->done, __ATOMIC_RELAXED);
    ht[hh] = now;
    hd[hh] = cur;
    hh = (hh + 1) & 15;
    if(hn < 16) {
      hn++;
    }
    if(now - t0 < QRL_WARM_MS) {
      continue;
    }
    {
      int k;
      int best = -1;
      long long best_age = -1;

      for(k = 0; k < hn; k++) {
        int idx = (hh - 1 - k + 16) % 16;

        if(now - ht[idx] >= QRL_WIN_MS && now - ht[idx] > best_age) {
          best = idx;
          best_age = now - ht[idx];
        }
      }
      if(best >= 0 && now > ht[best]) {
        bps = (cur - hd[best]) * 1000 / (now - ht[best]);
        if(bps < 0) {
          bps = 0;
        }
        have_win = 1;
      }
    }
    if(!have_win) {
      continue;
    }
    if(bps > t->q_peak_bps) {
      t->q_peak_bps = bps;
    }
    low = bps < QRL_LOW_ABS_BPS ||
          (t->q_peak_bps >= QRL_PEAK_HI_BPS && bps * 4 < t->q_peak_bps);
    if(!low) {
      good_ms += QRL_TICK_MS;
      low_ms = 0;
      if(good_ms >= QRL_GOOD_MS && t->q_relink_ts > 0 && !eff_logged &&
         t->q_relink_bad > 0) {
        eff_logged = 1;
        boot_trace("夸克 %s：换链后均速恢复到 %lld KB/s（换链前 %lld KB/s），"
                   "自动换链有效",
                   t->name, bps >> 10, t->q_relink_prev_bps >> 10);
        t->q_relink_bad = 0;
      }
      continue;
    }
    good_ms = 0;
    low_ms += QRL_TICK_MS;
    if(low_ms < QRL_LOW_MS) {
      continue;
    }
    if(t->q_relink_off > 0) {
      if(now < t->q_relink_off) {
        continue;
      }
      t->q_relink_off = 0;
      t->q_relink_bad = 0;
    }
    if(t->q_relink_ts > 0 && now - t->q_relink_ts < QRL_GAP_MS) {
      continue;
    }
    if(t->q_relink_ts > 0 && t->q_relink_bad >= QRL_BAD_MAX) {
      t->q_relink_off = now + QRL_OFF_MS;
      boot_trace("夸克 %s：自动换链连续 %d 次无效，本次下载停止自动换链"
                 "（%d 分钟后再允许）",
                 t->name, QRL_BAD_MAX, (int)(QRL_OFF_MS / 60000LL));
      continue;
    }
    if(t->q_relink_ws <= 0 || now - t->q_relink_ws > QRL_WIN_SPAN_MS) {
      t->q_relink_ws = now;
      t->q_relink_n = 0;
      cap_logged = 0;
    }
    if(t->q_relink_n >= QRL_MAX_WIN) {
      if(!cap_logged) {
        cap_logged = 1;
        boot_trace("夸克 %s：自动换链已达上限（30 分钟内 %d 次），"
                   "本次下载不再自动换链",
                   t->name, QRL_MAX_WIN);
      }
      continue;
    }
    {
      int grant = 0;

      pthread_mutex_lock(&g_qrel_lock);
      if(g_qrel_last_ms == 0 || now - g_qrel_last_ms >= QRL_GLOBAL_MS) {
        g_qrel_last_ms = now;
        grant = 1;
      }
      pthread_mutex_unlock(&g_qrel_lock);
      if(!grant) {
        continue;
      }
    }
    pthread_mutex_lock(&pool->lock);
    if(pool->result == 0 && !pool->abort && !pool->cancelled && !t->cancel) {
      t->q_relink_ts = now;
      t->q_relink_n++;
      t->q_relink_bad++;
      t->q_relink_prev_bps = bps;
      pool->result = SEG_RELINK;
      pool->abort = 1;
      boot_trace("夸克 %s：最近 %d 秒均速 %lld KB/s（峰值 %lld KB/s），"
                 "自动换新直链续传（本次第 %d 次，已完成 %lld/%lld 字节）",
                 t->name, (int)(QRL_WIN_MS / 1000), bps >> 10,
                 t->q_peak_bps >> 10, t->q_relink_n, t->done, t->total);
      pthread_mutex_unlock(&pool->lock);
      return NULL;
    }
    pthread_mutex_unlock(&pool->lock);
  }
}

/* A fixed pool of `conns` workers (8 for quark/links; baidu uses bd_conns). Each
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

/* 省空间暂停恢复（0.15.1）：位图/片内偏移沿用 map_save / map_load 的文本格式
 * 放在 tdir/trim.map，逐出块边界 evict_k（块 1..evict_k-1 已从盘上删除）与
 * 计数放在 tdir/trim.state。只在同一进程内暂停/继续之间使用：取消、退回普通
 * 下载、重启都会删整个分块目录。 */
static void
trim_map_save(const char *tdir, long long total, const unsigned char *bits,
              const long long *part, int n, int task_id) {
  char mpath[1100];
  char spath[1100];
  char tmp[1100];
  int evict_k = 1;
  long long rel = 0;
  long long served = 0;
  FILE *f;

  if(!tdir || !tdir[0]) {
    return;
  }
  (void)inst_trim_get_state(task_id, &evict_k, &rel, &served);
  snprintf(mpath, sizeof(mpath), "%s/trim.map", tdir);
  map_save(mpath, total, bits, part, n);

  snprintf(spath, sizeof(spath), "%s/trim.state", tdir);
  snprintf(tmp, sizeof(tmp), "%s.tmp", spath);
  f = fopen(tmp, "w");
  if(!f) {
    return;
  }
  fprintf(f, "PanDLTRIM1 %d %lld %lld\n", evict_k, rel, served);
  (void)fflush(f);
  (void)fsync(fileno(f));
  fclose(f);
  if(rename(tmp, spath) != 0) {
    unlink(tmp);
  }
}

static void
trim_map_clear(const char *tdir) {
  char p[1100];

  if(!tdir || !tdir[0]) {
    return;
  }
  snprintf(p, sizeof(p), "%s/trim.map", tdir);
  unlink(p);
  snprintf(p, sizeof(p), "%s/trim.map.tmp", tdir);
  unlink(p);
  snprintf(p, sizeof(p), "%s/trim.state", tdir);
  unlink(p);
  snprintf(p, sizeof(p), "%s/trim.state.tmp", tdir);
  unlink(p);
}

/* 读回落盘的位图：1 表示可用（bits/part 已填好，已删块也已置位），0 表示没
 * 有可用的进度。非已删块若块文件已经不在盘上，清掉对应位，绝不拿空位骗
 * 安装器。 */
static int
trim_map_load(const char *tdir, long long total, long long chunk_bytes,
              unsigned char *bits, long long *part, int n, int *evict_k_out,
              long long *rel_out, long long *served_out) {
  char mpath[1100];
  char spath[1100];
  char line[160];
  int evict_k = 1;
  long long rel = 0;
  long long served = 0;
  int i;

  if(!tdir || !tdir[0] || chunk_bytes <= 0) {
    return 0;
  }
  snprintf(spath, sizeof(spath), "%s/trim.state", tdir);
  {
    FILE *f = fopen(spath, "r");

    if(f) {
      if(fgets(line, sizeof(line), f) &&
         !strncmp(line, "PanDLTRIM1 ", 11)) {
        int ek = 1;
        long long r = 0;
        long long sv = 0;

        if(sscanf(line + 11, "%d %lld %lld", &ek, &r, &sv) == 3) {
          evict_k = ek > 1 ? ek : 1;
          rel = r > 0 ? r : 0;
          served = sv > 0 ? sv : 0;
        }
      }
      fclose(f);
    }
  }
  snprintf(mpath, sizeof(mpath), "%s/trim.map", tdir);
  memset(bits, 0, (size_t)((n + 7) / 8));
  if(map_load(mpath, total, total, bits, part, n) < 0) {
    return 0;
  }
  for(i = 0; i < n; i++) {
    int k = (int)(((long long)i * SEG_BYTES) / chunk_bytes);
    long long b = (long long)i * SEG_BYTES;
    long long e = b + SEG_BYTES;

    if(e > total) {
      e = total;
    }
    if(k >= 1 && k < evict_k) {
      /* 整块已释放：不用 worker 重下，位图置位让回环源走网盘现取。 */
      bits[i >> 3] |= (unsigned char)(1u << (i & 7));
      part[i] = 0;
      continue;
    }
    if((bits[i >> 3] & (1u << (i & 7))) || part[i] > 0) {
      char cp[1100];
      struct stat st;

      snprintf(cp, sizeof(cp), "%s/c%05d", tdir, k);
      if(stat(cp, &st) != 0 || st.st_size <= 0) {
        bits[i >> 3] &= (unsigned char)~(1u << (i & 7));
        part[i] = 0;
        continue;
      }
      if(part[i] > 0) {
        long long coff = b + part[i] - (long long)k * chunk_bytes;

        if(coff < 0 || (long long)st.st_size < coff) {
          bits[i >> 3] &= (unsigned char)~(1u << (i & 7));
          part[i] = 0;
        }
      }
    }
  }
  *evict_k_out = evict_k;
  *rel_out = rel;
  *served_out = served;
  return 1;
}

/* Claims the next unfinished range for one worker. Called with pool->lock
 * held. Returns 1 when r was filled, 0 when nothing is left to fetch.
 *
 * 边下边装（0.14.2）：PS5 的读请求会卡在它正在等的那一片上（实测包尾元数据
 * 在倒数第 3 片，第一次真机测试就因为按顺序要等它几分钟，BGFT 等 120 秒后
 * 用 0x80431068 放弃）。所以先问回环源有没有等待中的读请求，把那片提前领取；
 * 没有才按 order[] 顺序走。 */
static int
seg_claim(seg_pool *pool, seg_range *r) {
  for(;;) {
    int pick = -1;
    long long begin;
    long long end;

    if(pool->stream && pool->claimed) {
      long long want = inst_stream_want(pool->t->id);

      if(want >= 0) {
        int wi = (int)((pool->map_pkg > 0 ? pool->map_base + want : want) /
                       SEG_BYTES);

        if(wi >= 0 && wi < pool->nbits && !pool->claimed[wi] &&
           !(pool->bits[wi >> 3] & (1u << (wi & 7)))) {
          pick = wi;
          boot_trace("边下边装 %s：PS5 卡在第 %d 片（偏移 %lld），提前领取",
                     pool->t->name, wi, want);
        }
      }
    }
    while(pick < 0 && pool->next < pool->order_n) {
      int next = pool->order[pool->next];

      pool->next++;
      if(pool->claimed && pool->claimed[next]) {
        continue;
      }
      if(pool->bits[next >> 3] & (1u << (next & 7))) {
        continue;
      }
      pick = next;
    }
    if(pick < 0) {
      return 0;
    }
    /* A range that a previous stop left half-written resumes at the byte it
     * reached, not at its start. This is the difference between a pause costing
     * the bytes still in flight and a pause costing the whole file. */
    begin = (long long)pick * SEG_BYTES + pool->part[pick];
    end = (long long)pick * SEG_BYTES + SEG_BYTES - 1;
    if(end >= pool->total) {
      end = pool->total - 1;
    }
    if(begin > end) {
      /* Already whole but the bit was lost; adopt it instead of asking for an
       * empty range, which some CDNs answer 416. */
      pool->bits[pick >> 3] |= (unsigned char)(1u << (pick & 7));
      pool->part[pick] = 0;
      pool->complete++;
      continue;
    }
    if(pool->claimed) {
      pool->claimed[pick] = 1;
    }
    r->idx = pick;
    r->begin = begin;
    r->end = end;
    r->offset = 0;
    r->cfd = -1;
    r->ck = -1;
    r->errbody_len = 0;
    r->errbody[0] = 0;
    return 1;
  }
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

    if(pool->trim && inst_stream_dead(r->t->id)) {
      /* 省空间：安装器已被拒/被顶替，或者会话没了，再下也是白占磁盘。 */
      if(r->cfd >= 0) {
        close(r->cfd);
        r->cfd = -1;
      }
      pthread_mutex_lock(&pool->lock);
      if(pool->result == 0) {
        pool->result = -5;
      }
      pool->abort = 1;
      pthread_mutex_unlock(&pool->lock);
      break;
    }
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
    if(r->cfd >= 0) {
      /* 范围下完/失败就关掉分块 fd：已 unlink 的块要等最后一个 fd 关掉才
       * 真正把空间还给磁盘。 */
      close(r->cfd);
      r->cfd = -1;
      r->ck = -1;
    }
    if(pool->trim && w->rc != -2 && inst_stream_dead(r->t->id)) {
      w->rc = -5;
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
      /* 0.29.1：分片重试成功、真正推进后清掉上一次失败留下的提示。此前
       * 某片超时重试成功，t->err 里的“读取超时”会一直留在页面上，看起来像
       * 卡死（issue #2）。只在本次分段还没有失败结果时清，真正的失败提示
       * 留给任务报错。 */
      if(pool->result == 0 && !pool->abort) {
        r->t->err[0] = 0;
      }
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
/* RAR 存储映射：按当前已完成/半完成 RAR 分片把 pkg 坐标区间逐个标为就绪。
 * 与 stream_seed_locked 不同，这里允许段边界不与 SEG_BYTES 对齐。 */
static void
seg_map_seed(int task_id, const seg_pool *pool, int n, long long rtotal) {
  int i;

  for(i = 0; i < n; i++) {
    long long b = (long long)i * SEG_BYTES;
    long long e = b + SEG_BYTES;
    long long lo;
    long long hi;

    if(e > rtotal) {
      e = rtotal;
    }
    if(!(pool->bits[i >> 3] & (1u << (i & 7)))) {
      e = b + pool->part[i];
      if(e > rtotal) {
        e = rtotal;
      }
    }
    if(e <= b) {
      continue;
    }
    lo = b - pool->map_base;
    hi = e - pool->map_base;
    if(lo < 0) {
      lo = 0;
    }
    if(hi > pool->map_pkg) {
      hi = pool->map_pkg;
    }
    if(hi > lo) {
      inst_stream_mark(task_id, lo, hi);
    }
  }
}

static void
seg_order_push(seg_pool *pool, int idx) {
  int i;

  if(idx < 0 || idx >= pool->nbits) {
    return;
  }
  for(i = 0; i < pool->order_n; i++) {
    if(pool->order[i] == idx) {
      return;
    }
  }
  pool->order[pool->order_n++] = idx;
}

static int
dl_segmented(dl_task *t, int fd, long long disk, long long total, int conns,
             int trim, const char *tdir, const char *map_name,
             long long map_base, long long map_pkg) {
  int n = (int)((total + SEG_BYTES - 1) / SEG_BYTES);
  int result = 0;
  long long done_bytes = 0;
  long long part_bytes = 0;
  int i;
  seg_pool pool;
  seg_pool_worker *w = NULL;
  char hdrs[QUARK_COOKIE_MAX + 96];
  const char *ua;
  int trim_keep = 0;
  int trim_ev_k = 1;
  long long trim_rel = 0;
  long long trim_served = 0;
  int mon_started = 0;

  if(conns < 1) {
    conns = 1;
  }
  if(conns > DL_CONNS_MAX) {
    conns = DL_CONNS_MAX;
  }

  if(n <= 0) {
    return 0;
  }
  /* 4096 片 = 128 GiB；省空间要装的下 100 GB 以上的包，放宽到 32768 片
   * （1 TiB）。分片自己的数组都很小（每片几十字节），内存不是问题。 */
  if(n > 32768) {
    snprintf(t->err, sizeof(t->err), "文件分片过多");
    return -3;
  }

  /* Pre-size the file so pwrite to a high offset cannot run off the end and the
   * final size is right even while the tail ranges are still unwritten.
   * 省空间模式没有 .part，数据写进分块文件，不预分配。 */
  if(!trim && ftruncate(fd, (off_t)total) != 0) {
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
  pool.trim = trim;
  pool.map_base = map_pkg > 0 ? map_base : 0;
  pool.map_pkg = map_pkg > 0 ? map_pkg : 0;
  if(pool.map_pkg > 0 && map_name) {
    snprintf(pool.map_pkg_name, sizeof(pool.map_pkg_name), "%s", map_name);
  }
  if(trim && tdir) {
    snprintf(pool.tdir, sizeof(pool.tdir), "%s", tdir);
  }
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
  if(trim) {
    /* 省空间：优先读暂停时落盘的 trim.map（含片内偏移与已删块信息）；没有
     * 落盘位图但安装会话还活着（百度换链重入）则从回环源就绪位图恢复。 */
    if(trim_map_load(tdir, total, 2 * SEG_BYTES, pool.bits, pool.part, n,
                     &trim_ev_k, &trim_rel, &trim_served)) {
      trim_keep = 1;
      boot_trace("边下边装（省空间） %s：读到暂停保存的位图，恢复分片进度"
                 "（已释放至第 %d 块）",
                 t->name, trim_ev_k);
    } else if(inst_trim_live(t->id)) {
      for(i = 0; i < n; i++) {
        long long b = (long long)i * SEG_BYTES;
        long long e = b + SEG_BYTES;

        if(e > total) {
          e = total;
        }
        if(inst_stream_seg_ready(t->id, b, e - b)) {
          pool.bits[i >> 3] |= (unsigned char)(1u << (i & 7));
        }
      }
    }
    pool.complete = 0;
    for(i = 0; i < n; i++) {
      if(pool.bits[i >> 3] & (1u << (i & 7))) {
        pool.complete++;
      }
    }
  } else {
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

  pool.order = (int *)calloc((size_t)n, sizeof(int));
  if(!pool.order) {
    free(pool.part);
    free(pool.bits);
    pthread_mutex_destroy(&pool.lock);
    snprintf(t->err, sizeof(t->err), "内存不足");
    return -3;
  }

  /* 0.14.1 边下边装：只对 .pkg / .fpkg 的分片下载开启（小文件和不支持 Range
   * 的源仍走单连接，下载完成后才装）。这里 .part 已按 total 预分配，map 已
   * 载入，回环源可以开始服务；安装器按需读，没下载到的块由 reader 等待。
   * 百度换链会重入本函数：已发起且活着的安装不重复调 Sony，只重新预置位图；
   * 已被安装器拒绝过的任务不再重新发起（换链重入时重发起会把下载尾巴再挂
   * 一次安装器，失败还是得等下载完整包装），等下载完成由完成路径装。 */
  if(trim) {
    if(trim_keep ? inst_trim_resumable(t->id) : inst_trim_live(t->id)) {
      /* 暂停未超时（或换链重入）：会话还活着，继续用。 */
      pool.stream = 1;
      if(trim_keep) {
        inst_trim_restore_state(t->id, trim_ev_k, trim_rel, trim_served);
      }
      inst_stream_seed(t->id, pool.bits, pool.part, n);
      boot_trace("边下边装（省空间） %s：沿用已发起的安装，跳过已下好的分片",
                 t->name);
    } else {
      char serr[220];
      int rc;

      serr[0] = 0;
      rc = inst_stream_begin_trim(t->id, tdir, t->name, total, 2 * SEG_BYTES,
                                  trim_keep, serr, sizeof(serr));
      if(rc != 0) {
        free(pool.order);
        free(pool.part);
        free(pool.bits);
        pthread_mutex_destroy(&pool.lock);
        boot_trace("边下边装（省空间） %s 未启动：%s（退回普通下载）", t->name,
                   serr[0] ? serr : "未知原因");
        return -6;
      }
      pool.stream = 1;
      if(trim_keep) {
        inst_trim_restore_state(t->id, trim_ev_k, trim_rel, trim_served);
      }
      inst_stream_seed(t->id, pool.bits, pool.part, n);
      boot_trace("边下边装（省空间） %s：%s，先下尾部 3 片再顺序下载"
                 "（分块 %lld MiB，共 %d 块）",
                 t->name,
                 trim_keep ? "原安装已失效，保留未删分块重新发起安装" : "已发起安装器",
                 (2 * SEG_BYTES) >> 20,
                 (int)((total + 2 * SEG_BYTES - 1) / (2 * SEG_BYTES)));
    }
    dl_trim_arm(t->id, pool.url, pool.hdrs, ua);
  } else if(!t->inst_skip && !t->inst_no_stream &&
            (pool.map_pkg > 0 ||
             (g_stream_install && !g_inst_after && inst_pkg_name(t->name)))) {
    int live = inst_stream_live(t->id);

    if(live) {
      if(pool.map_pkg > 0) {
        seg_map_seed(t->id, &pool, n, total);
      } else {
        inst_stream_seed(t->id, pool.bits, pool.part, n);
      }
      pool.stream = 1;
      boot_trace("边下边装 %s：沿用已发起的安装，继续从 .part 供数", t->name);
    } else if(inst_stream_blocked(t->id)) {
      boot_trace("边下边装 %s：已发起过且被安装器拒绝，等下载完再整包装", t->name);
    } else {
      char serr[220];
      char spath[1024];
      int ok = 0;

      serr[0] = 0;
      if(path_join(spath, sizeof(spath), t->dir, t->name, ".part") == 0) {
        if(pool.map_pkg > 0) {
          ok = inst_stream_begin_at(t->id, spath, pool.map_pkg_name, pool.map_pkg,
                                    total, pool.map_base, NULL, NULL, 0, serr,
                                    sizeof(serr)) == 0;
        } else {
          ok = inst_stream_begin(t->id, spath, t->name, total, pool.bits,
                                 pool.part, n, serr, sizeof(serr)) == 0;
        }
      } else {
        snprintf(serr, sizeof(serr), "路径过长");
      }
      if(ok) {
        pool.stream = 1;
        if(pool.map_pkg > 0) {
          seg_map_seed(t->id, &pool, n, total);
          boot_trace("边下边装（RAR 存储映射）%s：已对内嵌 %s 发起安装，"
                     "优先下包尾元数据与包头条",
                     t->name, pool.map_pkg_name);
        } else {
          boot_trace("边下边装 %s：已发起安装器，先下尾部 3 片再顺序下载",
                     t->name);
        }
      } else {
        boot_trace("边下边装 %s 未启动：%s（按普通下载继续）", t->name, serr);
      }
    }
  }

  /* 领取顺序：普通下载从 0 顺序往后；边下边装先下最后 3 片。BGFT 一开始先读
   * 文件头 64 KiB 和尾部 ~55 MiB 的包元数据（实测），尾部那 3 片（≥96 MiB，
   * 覆盖文件最后 64 MiB 以内的任何偏移）到位之后它才开始顺序拉取，而下载
   * 正好也在顺序推进。0.14.1 只排了尾部 2 片：真机上尾部读落在倒数第 3 片，
   * 等它按顺序轮到要几分钟，BGFT 120 秒就用 0x80431068 放弃了。 */
  if(pool.stream && pool.map_pkg > 0) {
    long long last = pool.map_base + pool.map_pkg - 1;
    int last_seg;
    int j;

    if(last < 0 || last >= total) {
      last = total - 1;
    }
    last_seg = (int)(last / SEG_BYTES);
    for(j = last_seg; j > last_seg - 3 && j >= 0; j--) {
      seg_order_push(&pool, j);
    }
    seg_order_push(&pool, (int)(pool.map_base / SEG_BYTES));
    for(i = 0; i < n; i++) {
      seg_order_push(&pool, i);
    }
  } else if(pool.stream) {
    int tail = n < 3 ? n : 3;

    for(i = n - 1; i >= n - tail; i--) {
      pool.order[pool.order_n++] = i;
    }
    for(i = 0; i < n - tail; i++) {
      pool.order[pool.order_n++] = i;
    }
  } else {
    for(i = 0; i < n; i++) {
      pool.order[pool.order_n++] = i;
    }
  }

  pool.claimed = (unsigned char *)calloc((size_t)n, 1);
  w = (seg_pool_worker *)calloc((size_t)conns, sizeof(*w));
  if(!pool.claimed || !w) {
    free(w);
    free(pool.claimed);
    free(pool.order);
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
  /* 0.29.0 夸克低速自动换链监测：只挂在带 fid 的夸克任务上（开关 q_relink，
   * 默认开）。worker 全部退出后用 mon_stop 唤停并 join，再按 pool.result
   * 决定退出码，保证线程不会比本函数的栈变量活得久。 */
  if(g_q_relink && t->fid[0] && task_src(t) != DL_SRC_BAIDU && !t->cancel &&
     pool.result == 0) {
    if(pthread_create(&pool.mon, NULL, seg_speed_mon, &pool) == 0) {
      mon_started = 1;
    }
  }
  for(i = 0; i < conns; i++) {
    if(w[i].started) {
      pthread_join(w[i].th, NULL);
    }
  }
  if(mon_started) {
    __atomic_store_n(&pool.mon_stop, 1, __ATOMIC_RELAXED);
    pthread_join(pool.mon, NULL);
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
  if(trim) {
    /* 省空间：没有 .part 可改名，也不保存位图（暂停/失败即从头下）。 */
    if(result == 0) {
      trim_map_clear(tdir);
      inst_stream_done(t->id);
      t->notkept = 1;
      boot_trace("边下边装（省空间） %s：下载完成 %lld 字节，安装器继续拉取剩余部分",
                 t->name, total);
    } else if(result == -4) {
      /* 百度换链：会话还活着，分块与安装都保留，下一次重入接着下。 */
      boot_trace("百度 %s：换新直链后继续省空间边下边装（已完成 %lld/%lld）",
                 t->name, t->done, total);
    } else if(result == SEG_RELINK && !t->pause) {
      /* 0.29.0 夸克低速自动换链：同百度换链，会话、分块与原位图都保留，
       * 由 dl_run_trim 换链后重入续下。暂停同时落下时让位给下面的暂停分支
       * （落盘 trim.map 并保留进度）。 */
      boot_trace("夸克 %s：自动换新直链后继续省空间边下边装（已完成 %lld/%lld）",
                 t->name, t->done, total);
    } else if(t->pause) {
      /* 0.15.1 可恢复暂停：不中止安装会话、不删分块目录，把位图/片内偏移与
       * 逐出状态落盘。PS5 继续用本地未删分块安装；已删块它若回头读，回环
       * 源按 Range 从网盘现取。恢复下载时只补没下到的分片。 */
      trim_map_save(tdir, total, pool.bits, pool.part, n, t->id);
      snprintf(t->err, sizeof(t->err), "已暂停下载（保留进度）");
      if(inst_trim_live(t->id)) {
        boot_trace("边下边装（省空间） %s：已暂停下载并保存进度，PS5 继续读取"
                   "本地数据（%lld/%lld 字节）",
                   t->name, t->done, total);
      } else {
        boot_trace("边下边装（省空间） %s：已暂停下载并保存进度（安装会话已结束，"
                   "继续时重新发起安装，%lld/%lld 字节）",
                   t->name, t->done, total);
      }
    } else if(result == -5) {
      inst_stream_abort(t->id, "安装器已中止");
      inst_trim_drop(tdir);
      dl_trim_release(t->id);
      boot_trace("边下边装（省空间） %s：安装器已中止或会被别的安装顶替，"
                 "退回普通下载", t->name);
    } else if(result == -1 && !t->cancel && !t->pause) {
      /* 可重试的网络错误：安装会话还活着，已下好的分块也都在。不中止、
       * 不删目录，由 dl_run_trim 带着进度重入（能从就绪位图恢复已完成
       * 的分片；只有出错的那一片要重下）。 */
      boot_trace("边下边装（省空间） %s：分片出错，保留进度重试（已完成 %lld/%lld）",
                 t->name, t->done, total);
    } else {
      inst_stream_abort(t->id, result == -2 ? "下载已暂停或取消" : "下载中断");
      /* 会话若已被别的安装顶替，abort 不会替我们清目录，这里补一刀。 */
      inst_trim_drop(tdir);
      boot_trace("边下边装（省空间） %s：未完成（rc=%d），已清理临时分块，"
                 "不保留进度", t->name, result);
    }
    free(w);
    free(pool.claimed);
    free(pool.order);
    free(pool.part);
    free(pool.bits);
    pthread_mutex_destroy(&pool.lock);
    return result;
  }
  if(pool.stream && result != 0 && result != -4 && result != SEG_RELINK) {
    /* -4 是百度换新直链后重入、SEG_RELINK 是夸克低速自动换链后重入，两种
     * 情况下流式安装都还活着，不能中止；其余失败（暂停、取消、永久错误、
     * 没领完）都让等数据的回环读请求立刻收场。 */
    inst_stream_abort(t->id, result == -2 ? "下载已暂停或取消" : "下载中断");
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
  free(pool.claimed);
  free(pool.order);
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
 * Baidu refuses the whole range pool outright and the download falls back to the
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

/* 回读失败时刷新 tref 直链快照。用任务自身的 fid / 百度路径重新 mint，写到
 * 临时副本上，不碰正在跑的下载任务的 t->url。5 秒内只真正 mint 一次，并发
 * 的回环线程直接复用刚刷新的快照。 */
static int
dl_trim_rearm(int task_id) {
  dl_task *tmp = NULL;
  char hdrs[QUARK_COOKIE_MAX + 96];
  char fresh[QUARK_URL_MAX];
  char qerr[300];
  const char *ua;
  static time_t last_rearm = 0;
  time_t now = time(NULL);
  int i;

  pthread_mutex_lock(&g_tref_lock);
  if(last_rearm != 0 && now - last_rearm < 5) {
    pthread_mutex_unlock(&g_tref_lock);
    return 0;
  }
  last_rearm = now;
  pthread_mutex_unlock(&g_tref_lock);

  tmp = (dl_task *)malloc(sizeof(*tmp));
  if(!tmp) {
    return -1;
  }
  pthread_mutex_lock(&g_lock);
  for(i = 0; i < g_count; i++) {
    if(g_task[i].id == task_id) {
      *tmp = g_task[i];
      break;
    }
  }
  pthread_mutex_unlock(&g_lock);
  if(i >= g_count || !tmp->id) {
    free(tmp);
    return -1;
  }

  qerr[0] = 0;
  fresh[0] = 0;
  if(task_src(tmp) == DL_SRC_BAIDU && tmp->srcpath[0]) {
    int dlna = 0;
    int classic = 0;

    if(bd_mint_link(tmp, &dlna, &classic, qerr, sizeof(qerr)) != 0) {
      free(tmp);
      return -1;
    }
    snprintf(fresh, sizeof(fresh), "%s", tmp->url);
  } else if(tmp->fid[0]) {
    if(quark_direct_fresh(tmp->fid, fresh, sizeof(fresh), qerr,
                          sizeof(qerr))) {
      free(tmp);
      return -1;
    }
    dl_set_cookie(quark_download_cookie());
  } else if(tmp->url[0]) {
    snprintf(fresh, sizeof(fresh), "%s", tmp->url);
  } else {
    free(tmp);
    return -1;
  }

  ua = task_ua(tmp);
  hdr_snapshot_for(tmp, hdrs, sizeof(hdrs));
  dl_trim_arm(task_id, fresh, hdrs, ua);
  free(tmp);
  boot_trace("边下边装（省空间）：回读直链已换新（任务 #%d）", task_id);
  return 0;
}

/* 0.15.0 省空间分片下载的驱动：和普通分片一样在百度 403/412 时换新直链
 * 重入（此时安装会话还活着，dl_segmented 会从就绪位图恢复分片进度）；
 * 0.29.0 起夸克低速自动换链（SEG_RELINK）也在这里换链后重入。 */
static int
dl_run_trim(dl_task *t, long long total, int conns, const char *tdir) {
  int bd_refreshes = 0;
  int retries = 0;
  int seg;

  for(;;) {
    seg = dl_segmented(t, -1, 0, total, conns, 1, tdir, NULL, 0, 0);
    if(seg == SEG_RELINK && !t->cancel && t->fid[0] &&
       task_src(t) != DL_SRC_BAIDU) {
      char fresh[QUARK_URL_MAX];
      char qerr[300];

      /* 0.29.0 夸克低速自动换链：省空间会话、未删分块与就绪位图都不动，
       * 换链后重入会重新 dl_trim_arm 回读快照并只补没下到的分片。 */
      if(quark_direct_fresh(t->fid, fresh, sizeof(fresh), qerr,
                            sizeof(qerr)) == 0) {
        snprintf(t->url, sizeof(t->url), "%s", fresh);
        dl_set_cookie(quark_download_cookie());
        t->err[0] = 0;
        boot_trace("夸克 %s：已换新直链，继续省空间边下边装（本次第 %d 次"
                   "自动换链，已完成 %lld/%lld 字节）",
                   t->name, t->q_relink_n, t->done, total);
        continue;
      }
      boot_trace("夸克 %s：省空间自动换链取直链失败（%.100s），沿用旧直链继续",
                 t->name, qerr);
      sleep(2);
      continue;
    }
    if(seg == -4 && task_src(t) == DL_SRC_BAIDU && !t->cancel &&
       bd_refreshes < BD_SEG_REFRESH) {
      char again_err[300];
      int dlna = 0;
      int classic = 0;

      bd_refreshes++;
      if(bd_mint_link(t, &dlna, &classic, again_err, sizeof(again_err)) == 0) {
        t->err[0] = 0;
        boot_trace("百度 %s：省空间分片被 403/412 拒绝，换新直链续传（第 %d 次），"
                   "已完成 %lld/%lld 字节",
                   t->name, bd_refreshes, t->done, total);
        continue;
      }
      snprintf(t->err, sizeof(t->err), "换直链失败：%.80s", again_err);
      boot_trace("百度 %s：省空间分片被拒后换直链失败：%.80s", t->name,
                 again_err);
      break;
    }
    if(seg == -1 && !t->cancel && !t->pause && retries < 4) {
      unsigned shift = (unsigned)retries;

      retries++;
      if(shift > 2) {
        shift = 2;
      }
      sleep(1u << shift);
      continue;
    }
    break;
  }
  return seg;
}

/* 预扫描窗口缓冲：写满或判定完成即让 http_perform 提前中止。 */
typedef struct {
  unsigned char *buf;
  size_t cap;
  size_t got;
} rar_win_sink;

static int
rar_win_write(void *ctx, const void *data, size_t len) {
  rar_win_sink *w = (rar_win_sink *)ctx;
  size_t room;
  size_t n;

  if(w->got >= w->cap) {
    return -1;
  }
  room = w->cap - w->got;
  n = len < room ? len : room;
  memcpy(w->buf + w->got, data, n);
  w->got += n;
  return (w->got >= w->cap) ? -1 : 0;
}

/* 0.17.0 边下边装：单个 .rar（0.17.1 起含 .zip）内的 .pkg/.fpkg。
 * 返回值约定：
 *   0  = 本次任务已完整处理（Path A 存好原压缩包，或 Path B 解压出 pkg 并供数完成）；
 *   -1 = 可重试的网络/传输失败（调用方直接返回，fd 已由本函数关闭）；
 *   -2 = 暂停或取消（调用方直接返回，fd 已关闭）；
 *   -3 = 永久失败（数据损坏/磁盘不足等，调用方直接返回，fd 已关闭）；
 *   1  = 不适合边下边装（退回普通压缩包下载），fd 保持打开且 have 进度不变。 */

/* 沿 t->name 的相对父目录链自内向外 rmdir：rmdir 只删空目录，所以目录里还有
 * 解压出的 pkg 或其他文件时立即停下，绝不会误删内容，也不会删 t->dir 本身。 */
static void
prune_empty_parents(const dl_task *t) {
  char rel[512];
  char full[1200];
  size_t n;
  char *slash;

  if(!t || !t->name[0] || !t->dir[0]) {
    return;
  }
  n = strlen(t->name);
  if(n >= sizeof(rel)) {
    return;
  }
  memcpy(rel, t->name, n + 1);
  slash = strrchr(rel, '/');
  if(!slash || slash == rel) {
    return;
  }
  *slash = 0;
  while(rel[0]) {
    if(path_join(full, sizeof(full), t->dir, rel, "") != 0) {
      return;
    }
    if(rmdir(full) != 0 && errno != ENOENT) {
      return;
    }
    slash = strrchr(rel, '/');
    if(slash) {
      *slash = 0;
    } else {
      rel[0] = 0;
    }
  }
}

typedef struct {
  const char *url;
  const char *hdrs;
  const char *ua;
  volatile int *cancel;
  int net_fail; /* 网络/HTTP 错误（非用户取消）：1 */
} zip_http_rd;

/* zip_scan_pkg 的区间读取：必须拿到 206 且写满 len 字节；写满 cap 时 sink 主动
 * 中止 http_perform 以提前断开连接，所以成功与否看 status + got 而不是 rc。 */
static int
zip_http_range_read(void *vctx, long long off, size_t len, unsigned char *dst) {
  zip_http_rd *c = (zip_http_rd *)vctx;
  http_req req;
  http_result res;
  rar_win_sink sink;

  memset(&req, 0, sizeof(req));
  memset(&res, 0, sizeof(res));
  memset(&sink, 0, sizeof(sink));
  sink.buf = dst;
  sink.cap = len;
  req.url = c->url;
  req.extra_headers = (c->hdrs && c->hdrs[0]) ? c->hdrs : NULL;
  req.user_agent = c->ua;
  req.range_from = off;
  req.range_end = off + (long long)len - 1;
  req.write = rar_win_write;
  req.write_ctx = &sink;
  req.abort = c->cancel;
  req.timeout_ms = 15000;
  req.read_ms = 20000;
  req.max_redirects = 5;
  (void)http_perform(&req, &res);
  if(res.status == 206 && sink.got == len) {
    return 0;
  }
  if(!c->cancel || !*c->cancel) {
    c->net_fail = 1;
  }
  return 1;
}

/* 0.24.0 自动安装门禁：远程/压缩包内嵌 pkg 解析的读取回调。base 为 pkg 在远程
 * 文件（普通 pkg 为 0，压缩包内嵌 pkg 为包内 pkg 数据绝对偏移）中的起点。 */
typedef struct {
  zip_http_rd *rd;
  long long base;
} dl_pkg_remote_ctx;

static int
dl_pkg_remote_read(void *vctx, long long off, unsigned char *buf, size_t len) {
  dl_pkg_remote_ctx *c = (dl_pkg_remote_ctx *)vctx;

  if(!c || !c->rd || off < 0 || c->base < 0) {
    return -1;
  }
  return zip_http_range_read(c->rd, c->base + off, len, buf);
}

/* dl_pkg_decide_remote 的三种结果。 */
#define DL_PKG_DECIDE_INSTALL 0
#define DL_PKG_DECIDE_SKIP 1
#define DL_PKG_DECIDE_DEFER 2

/* 通过 Range 预读 pkg 头（含条目表与 PARAM.SFO），按 ps5upload pkg_info_kind
 * 判定类型并结合已安装状态：只有基本游戏本体且未安装才返回 INSTALL。
 *   SKIP  —— 明确不自动安装：非游戏本体（补丁/更新包、DLC、应用、其它）或基本
 *            游戏已安装，why 写好中文原因；
 *   DEFER —— 读取/解析失败、或解析不出 TITLE_ID 无法判断是否已装（网络、无
 *            Range、非标准包）：下载前不发起流式安装，等下载完成后由
 *            dl_pkg_skip_local 本地判定（本地能读 SFO/param.json，判定更可靠）。 */
static int
dl_pkg_decide_remote(dl_task *t, const char *hdrs, const char *ua,
                     long long base_off, long long pkg_size, char *why,
                     size_t cap) {
  zip_http_rd rd;
  dl_pkg_remote_ctx ctx;
  int kind = INST_PKG_UNKNOWN;
  char tid[10];

  if(why && cap) {
    why[0] = 0;
  }
  if(!t || base_off < 0 || pkg_size <= 0) {
    if(why && cap) {
      snprintf(why, cap, "参数无效");
    }
    return DL_PKG_DECIDE_DEFER;
  }
  memset(&rd, 0, sizeof(rd));
  rd.url = t->url;
  rd.hdrs = hdrs;
  rd.ua = ua;
  rd.cancel = &t->cancel;
  ctx.rd = &rd;
  ctx.base = base_off;
  if(inst_pkg_scan(dl_pkg_remote_read, &ctx, 0, pkg_size, tid, &kind) != 0) {
    if(why && cap) {
      snprintf(why, cap, "预读 pkg 头失败");
    }
    return DL_PKG_DECIDE_DEFER;
  }
  if(kind != INST_PKG_GAME) {
    if(why && cap) {
      snprintf(why, cap, "非游戏本体（%s）", inst_pkg_kind_label(kind));
    }
    return DL_PKG_DECIDE_SKIP;
  }
  if(!tid[0]) {
    /* 0.28.3：类型是本体但取不到 TITLE_ID，远程无法核对是否已安装。不能当作
     * “未安装”直接开始边下边装/省空间（装完不留安装包，事后也没法再复核）；
     * 改为延后到下载完成后本地判定。 */
    if(why && cap) {
      snprintf(why, cap, "未识别到 TITLE_ID");
    }
    return DL_PKG_DECIDE_DEFER;
  }
  if(inst_title_installed(tid)) {
    if(why && cap) {
      snprintf(why, cap, "游戏已安装（%s）", tid);
    }
    return DL_PKG_DECIDE_SKIP;
  }
  if(why && cap) {
    snprintf(why, cap, "游戏本体未安装（%s）", tid);
  }
  return DL_PKG_DECIDE_INSTALL;
}

/* 本地 pkg 文件读取（path + pkg 起始偏移 off；pkg_size<=0 表示到文件末尾）。
 * 返回 1 跳过自动安装并写 why（非游戏本体 / 基本游戏已安装 / 无法识别 pkg
 * 类型）；返回 0 表示基本游戏本体且未安装，应自动安装。 */
static int
dl_pkg_skip_local(const char *path, long long off, long long pkg_size,
                  char *why, size_t cap) {
  char io[1200];
  const char *p;
  int kind = INST_PKG_UNKNOWN;
  char tid[10];

  if(why && cap) {
    why[0] = 0;
  }
  if(!path || !path[0] || off < 0) {
    if(why && cap) {
      snprintf(why, cap, "无法识别 pkg 类型");
    }
    return 1;
  }
  p = storage_io(path, io, sizeof(io));
  if(!p || !p[0] || inst_pkg_file_at(p, off, pkg_size, tid, &kind) != 0) {
    if(why && cap) {
      snprintf(why, cap, "无法识别 pkg 类型");
    }
    return 1;
  }
  if(kind != INST_PKG_GAME) {
    if(why && cap) {
      snprintf(why, cap, "非游戏本体（%s）", inst_pkg_kind_label(kind));
    }
    return 1;
  }
  if(tid[0] && inst_title_installed(tid)) {
    if(why && cap) {
      snprintf(why, cap, "游戏已安装（%s）", tid);
    }
    return 1;
  }
  return 0;
}

/* 0.20.0 单卷存储模式压缩包（RAR/ZIP method=0、未加密、非固实、pkg 完整连续）
 * 的边下边装（0.22.0 起在「自动选择」安装方式下启用）：沿用 0.17.x 的
 * Path A——dl_segmented 分片下载压缩包，回环源用 base_off/offset 映射把 pkg
 * 坐标平移到压缩包内 pkg 数据起点（尾部 3 片优先下载，PS5 一开始要读的包尾
 * 元数据直接命中分片），不经过任何解压器。下载完成后至少保留到安装数据拉完：
 * 省空间开启时由 post_inst 监视在供数完成后删除原压缩包，未开启则保留；若
 * 安装器没有接管或中途放弃（inst_stream_owned=0），保留 t->archive_after=1，
 * 由 worker 走标准 helper 解压流程兜底，已下载的压缩包不重下。
 * 返回 0：压缩包已完整下载（安装已由流式安装接管，或未接管转 helper 解压）；
 * -1 可重试网络失败 / -2 暂停或取消 / -3 永久失败（与 dl_attempt 一致）。 */
static int
dl_archive_store_stream(dl_task *t, int fd, long long have, long long total,
                        const char *part, const char *final,
                        const rar_pkg_info *info, int is_zip) {
  int conns = task_conns(t);
  int bd_refreshes = 0;
  int seg;
  int frc;

  boot_trace("下载完成后安装（压缩包·存储）%s：%s 内嵌 %s 为存储模式（解压 %lld "
             "字节、压缩数据 %lld 字节、m0，数据偏移 %lld），自动选择走偏移映射"
             "边下边装，%s",
             t->name, is_zip ? "ZIP" : (info->format == 5 ? "RAR5" : "RAR4"),
             info->pkg_name, info->pkg_size, info->pack_size, info->data_off,
             dl_stream_trim_enabled() ? "安装完成后删除原压缩包"
                                      : "保留原压缩包");
  for(;;) {
    seg = dl_segmented(t, fd, have, total, conns, 0, NULL, info->pkg_name,
                       info->data_off, info->pkg_size);
    if(seg == SEG_RELINK && !t->cancel && t->fid[0] &&
       task_src(t) != DL_SRC_BAIDU) {
      char fresh[QUARK_URL_MAX];
      char qerr[300];

      /* 0.29.0 夸克低速自动换链：偏移映射的流式安装会话仍在，
       * dl_segmented 重入时按 inst_stream_live 沿用安装与就绪位图。 */
      if(quark_direct_fresh(t->fid, fresh, sizeof(fresh), qerr,
                            sizeof(qerr)) == 0) {
        snprintf(t->url, sizeof(t->url), "%s", fresh);
        dl_set_cookie(quark_download_cookie());
        have = total;
        t->err[0] = 0;
        boot_trace("夸克 %s：已换新直链，继续压缩包存储映射边下边装"
                   "（本次第 %d 次自动换链，已完成 %lld/%lld 字节）",
                   t->name, t->q_relink_n, t->done, total);
        continue;
      }
      boot_trace("夸克 %s：自动换链取直链失败（%.100s），沿用旧直链继续",
                 t->name, qerr);
      sleep(2);
      continue;
    }
    if(seg != -4 || task_src(t) != DL_SRC_BAIDU || t->cancel ||
       bd_refreshes >= BD_SEG_REFRESH) {
      break;
    }
    {
      char again_err[300];
      int dlna = 0;
      int classic = 0;

      bd_refreshes++;
      if(bd_mint_link(t, &dlna, &classic, again_err, sizeof(again_err)) == 0) {
        t->err[0] = 0;
        have = total;
        boot_trace("百度 %s：压缩包分片被 403/412 拒绝，换新直链续传（第 %d 次）",
                   t->name, bd_refreshes);
        continue;
      }
      snprintf(t->err, sizeof(t->err), "换直链失败：%.80s", again_err);
      seg = -4;
      break;
    }
  }
  if(seg == 0) {
    int owned;

    if(fsync(fd) != 0) {
      inst_stream_abort(t->id, "落盘失败");
      close(fd);
      snprintf(t->err, sizeof(t->err), "落盘失败: %.100s", strerror(errno));
      return -1;
    }
    inst_stream_done(t->id);
    close(fd);
    t->total = total;
    t->done = total;
    frc = finish_file(t, part, final);
    if(frc != 0) {
      return frc;
    }
    owned = inst_stream_owned(t->id);
    if(owned) {
      /* 安装器已接管并由回环源读压缩包内的 pkg：不再由 worker 调 helper
       * 解压（原压缩包要保留给安装器继续读）。省空间开启时起监视，等 PS5
       * 把 pkg 全部拉完后删除原压缩包并把任务标为已安装；未开启则保留。 */
      t->archive_after = 0;
      t->arc_needs_helper = 0;
      t->arc_store_direct = 0;
      t->arc_data_off = 0;
      t->arc_pkg_rel[0] = 0;
      t->arc_pkg_size = 0;
      t->notkept = 0;
      t->err[0] = 0;
      if(dl_stream_trim_enabled()) {
        post_inst_watch_start(t->id, final, t->name, 2);
      }
      boot_trace("下载完成后安装（压缩包·存储）%s：%s 已下完并保留，内嵌 %s 由"
                 "边下边装继续安装（接管=1，省空间=%s）",
                 t->name, is_zip ? "ZIP" : "RAR", info->pkg_name,
                 dl_stream_trim_enabled() ? "开，安装数据拉完后删除原压缩包" :
                                            "关，保留原压缩包");
      return 0;
    }
    if(!owned && t->inst_no_stream) {
      /* 0.24.0 预检读不到内嵌 pkg 类型：本次没有发起流式安装，压缩包已完整
       * 落盘。保留 arc_store_direct 与内嵌偏移记录，交给 worker 的
       * dl_store_direct_install 本地判定类型后按偏移映射安装或跳过（不解压）。 */
      t->archive_after = 0;
      t->arc_needs_helper = 0;
      t->notkept = 0;
      boot_trace("下载完成后安装（压缩包·存储）%s：%s 已完整下载，内嵌 %s "
                 "预检读不到 pkg 类型未发起边下边装，下载完成后本地判定",
                 t->name, is_zip ? "ZIP" : "RAR", info->pkg_name);
      return 0;
    }
    /* 安装器未启动或被 PS5 放弃（如忙/超时）：压缩包已完整落盘，保留
     * archive_after 让 worker 走 wfm-7zip-helper 解压并安装最大 pkg。 */
    t->arc_store_direct = 0;
    t->arc_data_off = 0;
    boot_trace("下载完成后安装（压缩包·存储）%s：%s 已完整下载但边下边装未接管"
               "或已中断（接管=0），转 wfm-7zip-helper 解压后安装",
               t->name, is_zip ? "ZIP" : "RAR");
    return 0;
  }
  inst_stream_abort(t->id, t->pause ? "下载已暂停" : "下载中断");
  close(fd);
  if(t->pause || t->cancel || seg == -2) {
    return -2;
  }
  if(seg == -3) {
    return -3;
  }
  return -1;
}

/* 0.17.6：内存中的密码/确认状态清零。用 volatile 写避免被优化掉。 */
static void
wipe_secret(void *p, size_t n) {
  volatile unsigned char *v = (volatile unsigned char *)p;

  while(n--) {
    *v++ = 0;
  }
}

static void
clear_archive_secret(dl_task *t) {
  if(!t) {
    return;
  }
  wipe_secret(t->pwd, sizeof(t->pwd));
  t->need_pwd = 0;
  t->need_overwrite = 0;
  t->overwrite = 0;
  t->arc_needs_helper = 0;
  t->arc_pkg_rel[0] = 0;
  t->arc_pkg_size = 0;
  t->arc_store_direct = 0;
  t->arc_data_off = 0;
  t->arc_split = 0;
  t->arc_split_ready = 0;
  t->arc_split_resume = 0;
  t->arc_extracting = 0;
  t->arc_ex_done = 0;
  t->arc_ex_total = 0;
  t->arc_space_pause = 0;
}

/* 0.24.0 解压进度：helper PROGRESS 回调（worker 线程同步调用）与内置回退解压
 * 的条目回调（rarstream.c 调 rar_set_extract_progress 注册的函数）都只更新
 * 内存字段，由 dl_json 输出给页面显示“解压中 xx%”。 */
static void
arc_extract_progress(void *ctx, unsigned long long done,
                     unsigned long long total) {
  dl_task *t = (dl_task *)ctx;

  if(!t) {
    return;
  }
  pthread_mutex_lock(&g_lock);
  t->arc_ex_done = done > (unsigned long long)0x7fffffffffffffffULL
                     ? 0x7fffffffffffffffLL
                     : (long long)done;
  t->arc_ex_total = total > (unsigned long long)0x7fffffffffffffffULL
                      ? 0x7fffffffffffffffLL
                      : (long long)total;
  pthread_mutex_unlock(&g_lock);
}

static void
arc_extract_progress_local(int task_id, long long done, long long total) {
  int i;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < g_count; i++) {
    if(g_task[i].id == task_id) {
      g_task[i].arc_ex_done = done < 0 ? 0 : done;
      g_task[i].arc_ex_total = total < 0 ? 0 : total;
      break;
    }
  }
  pthread_mutex_unlock(&g_lock);
}

static void
arc_extract_begin(dl_task *t) {
  pthread_mutex_lock(&g_lock);
  t->arc_extracting = 1;
  t->arc_ex_done = 0;
  t->arc_ex_total = 0;
  pthread_mutex_unlock(&g_lock);
}

static void
arc_extract_end(dl_task *t) {
  pthread_mutex_lock(&g_lock);
  t->arc_extracting = 0;
  pthread_mutex_unlock(&g_lock);
}

/* ---- 0.17.8 分卷压缩包：分组成员检测、队列齐全检查、解压选举 ---- */

static int
arc_split_same_group(const arc_split_info *me, const char *name,
                     arc_split_info *out) {
  arc_split_info it;

  if(!arc_split_parse_name(name, &it)) {
    return 0;
  }
  if(it.kind != me->kind || strcmp(it.key, me->key) != 0) {
    return 0;
  }
  if(out) {
    *out = it;
  }
  return 1;
}

/* 0.25.0 起流式相关大量用到；定义在文件后部（split_stream_fmt 前）。 */
static int split_ci_ends(const char *s, const char *lit);

/* 0.26.0：是否为 ZIP 分卷（WinZip 分卷 .z01…+.zip，或数字分卷 .zip.001…）。
 * 普通单卷 .zip 解析为 ARC_SPLIT_ZIP number=0，是否真的是分卷另由
 * arc_split_active_locked 按队列判断。 */
static int
arc_split_is_zip_kind(const arc_split_info *me) {
  if(!me) {
    return 0;
  }
  if(me->kind == ARC_SPLIT_ZIP) {
    return 1;
  }
  if(me->kind == ARC_SPLIT_NUM && split_ci_ends(me->key, ".zip")) {
    return 1;
  }
  return 0;
}

/* 是否为激活的分卷组：旧式 base.rar 只有队列里出现同组 .rNN 才算分卷；
 * 数字分卷 .NNN 只对常见压缩包 base 或存在同组其它编号时才算，避免把普通
 * foo.001 当压缩包。需持有 g_lock。 */
static int
arc_split_active_locked(const arc_split_info *me, const dl_task *cur) {
  int i;

  if(me->kind == ARC_SPLIT_OLD && me->number == 0) {
    for(i = 0; i < g_count; i++) {
      const dl_task *e = &g_task[i];
      arc_split_info it;

      if(!e->id || e == cur || strcmp(e->dir, cur->dir) != 0) {
        continue;
      }
      if(arc_split_same_group(me, e->name, &it) && it.number >= 1) {
        return 1;
      }
    }
    return 0;
  }
  if(me->kind == ARC_SPLIT_NUM) {
    if(arc_split_base_is_archive(me->key)) {
      return 1;
    }
    for(i = 0; i < g_count; i++) {
      const dl_task *e = &g_task[i];
      arc_split_info it;

      if(!e->id || e == cur || strcmp(e->dir, cur->dir) != 0) {
        continue;
      }
      if(arc_split_same_group(me, e->name, &it) &&
         it.number != me->number) {
        return 1;
      }
    }
    return 0;
  }
  if(me->kind == ARC_SPLIT_ZIP) {
    if(me->number == 0) {
      /* 普通 .zip：队列里出现同组 .z01/.z02… 才算 WinZip 分卷 ZIP 的末卷，
       * 否则保持普通 ZIP 流程。 */
      for(i = 0; i < g_count; i++) {
        const dl_task *e = &g_task[i];
        arc_split_info it;

        if(!e->id || e == cur || strcmp(e->dir, cur->dir) != 0) {
          continue;
        }
        if(arc_split_same_group(me, e->name, &it) && it.number >= 1) {
          return 1;
        }
      }
      return 0;
    }
    return 1;
  }
  return 1;
}

/* 需持有 g_lock。 */
static int
arc_split_detect_locked(const dl_task *t, arc_split_info *out) {
  arc_split_info me;

  if(!t || !t->name[0] || !arc_split_parse_name(t->name, &me)) {
    return 0;
  }
  if(!arc_split_active_locked(&me, t)) {
    return 0;
  }
  if(out) {
    *out = me;
  }
  return 1;
}

static int
arc_split_detect(const dl_task *t, arc_split_info *out) {
  int rc;

  pthread_mutex_lock(&g_lock);
  rc = arc_split_detect_locked(t, out);
  pthread_mutex_unlock(&g_lock);
  return rc;
}

/* 在队列里收集与 t 同目录、同组分卷的任务名并核对连续性。
 * 返回 1 齐全（err 清空，可选 out_count/first 填卷数与首卷名），
 * -1 不齐（err 填缺失卷提示），0 不是分卷组。 */
static int
arc_split_check(dl_task *t, char *err, size_t cap, char *first,
                size_t firstcap, int *out_count) {
  arc_split_info me;
  char *names;
  const char *list[DL_MAX];
  int n = 0;
  int i;
  int rc;
  int cnt = 0;

  if(err && cap) {
    err[0] = 0;
  }
  if(first && firstcap) {
    first[0] = 0;
  }
  if(out_count) {
    *out_count = 0;
  }
  names = (char *)malloc((size_t)DL_MAX * 512u);
  if(!names) {
    if(err && cap) {
      snprintf(err, cap, "内存不足（分卷检查）");
    }
    return -1;
  }
  pthread_mutex_lock(&g_lock);
  if(!arc_split_detect_locked(t, &me)) {
    pthread_mutex_unlock(&g_lock);
    free(names);
    return 0;
  }
  for(i = 0; i < g_count && n < DL_MAX; i++) {
    const dl_task *e = &g_task[i];

    if(!e->id || strcmp(e->dir, t->dir) != 0) {
      continue;
    }
    if(!arc_split_same_group(&me, e->name, NULL)) {
      continue;
    }
    snprintf(names + (size_t)n * 512u, 512u, "%s", e->name);
    list[n] = names + (size_t)n * 512u;
    n++;
  }
  pthread_mutex_unlock(&g_lock);
  rc = arc_split_check_group(t->name, list, n, err, cap, first, firstcap,
                             &cnt);
  free(names);
  if(rc == 0) {
    if(out_count) {
      *out_count = cnt;
    }
    return 1;
  }
  return -1;
}

/* 需持有 g_lock：本分卷组其它卷是否都已完成（已下载就绪或已落 DL_DONE）。 */
static int
arc_split_all_ready_locked(const dl_task *t) {
  arc_split_info me;
  int i;

  if(!arc_split_detect_locked(t, &me)) {
    return 0;
  }
  for(i = 0; i < g_count; i++) {
    const dl_task *e = &g_task[i];

    if(!e->id || e == t || strcmp(e->dir, t->dir) != 0) {
      continue;
    }
    if(!arc_split_same_group(&me, e->name, NULL)) {
      continue;
    }
    if(!(e->arc_split_ready || e->state == DL_DONE ||
         e->state == DL_INSTALLED)) {
      return 0;
    }
  }
  return 1;
}

/* helper 解压成功后删除同组所有分卷压缩包文件，返回删除数量。 */
static int
arc_split_remove_archives(dl_task *t) {
  arc_split_info me;
  char *names;
  int n = 0;
  int i;
  int deleted = 0;

  names = (char *)malloc((size_t)DL_MAX * 512u);
  if(!names) {
    return 0;
  }
  pthread_mutex_lock(&g_lock);
  if(arc_split_detect_locked(t, &me)) {
    for(i = 0; i < g_count && n < DL_MAX; i++) {
      const dl_task *e = &g_task[i];

      if(!e->id || strcmp(e->dir, t->dir) != 0) {
        continue;
      }
      if(!arc_split_same_group(&me, e->name, NULL)) {
        continue;
      }
      snprintf(names + (size_t)n * 512u, 512u, "%s", e->name);
      n++;
    }
  }
  pthread_mutex_unlock(&g_lock);
  for(i = 0; i < n; i++) {
    char full[1024];

    if(path_join(full, sizeof(full), t->dir, names + (size_t)i * 512u, "") !=
       0) {
      continue;
    }
    if(unlink(full) == 0) {
      deleted++;
    } else if(errno != ENOENT) {
      boot_trace("下载完成后安装（分卷）%s：删除分卷失败 %s：%s", t->name,
                 full, strerror(errno));
    }
  }
  free(names);
  return deleted;
}

/* 0.30.3：解压成功后保留同组其它卷的已完成任务，不再从队列移除（用户要求
 * 队列里能看到整组分卷）。只清掉它们的压缩包密码等临时字段，并补一句文案说明
 * 分卷已随整组解压清理；状态（DL_DONE/DL_INSTALLED）、字节数与任务号都不动，
 * 持久化照常保留，用户可手动“清掉已完成”。 */
static void
arc_split_keep_siblings(dl_task *keep) {
  arc_split_info me;
  int i;

  pthread_mutex_lock(&g_lock);
  if(arc_split_detect_locked(keep, &me)) {
    for(i = 0; i < g_count; i++) {
      dl_task *e = &g_task[i];

      if(!e->id || e == keep || strcmp(e->dir, keep->dir) != 0) {
        continue;
      }
      if(!arc_split_same_group(&me, e->name, NULL)) {
        continue;
      }
      if(e->state != DL_DONE && e->state != DL_INSTALLED) {
        continue;
      }
      clear_archive_secret(e);
      if(!e->err[0]) {
        snprintf(e->err, sizeof(e->err),
                 "分卷压缩包已全部解压并清理，解压出的文件保留");
      }
    }
  }
  pthread_mutex_unlock(&g_lock);
}

/* 0.17.9：分卷 RAR 下载前预检发现加密但还没有密码时，把“等待输入密码”
 * 标记同步到同组分卷的所有未完成任务：排队中的直接转暂停，运行中的置
 * pause 让 worker 自行落 DL_PAUSED。提交密码后由 dl_archive_secret 统一
 * 填充并恢复整组，避免一粒输入其余分卷各弹一次密码。 */
static void
arc_split_mark_need_pwd(dl_task *t, const char *msg) {
  arc_split_info me;
  int i;

  if(!t || !t->id) {
    return;
  }
  pthread_mutex_lock(&g_lock);
  if(arc_split_detect_locked(t, &me)) {
    for(i = 0; i < g_count; i++) {
      dl_task *e = &g_task[i];

      if(!e->id || strcmp(e->dir, t->dir) != 0) {
        continue;
      }
      if(!arc_split_same_group(&me, e->name, NULL)) {
        continue;
      }
      if(e->state == DL_DONE || e->state == DL_INSTALLED ||
         e->state == DL_CANCELED || e->state == DL_FAILED) {
        continue;
      }
      if(e->pwd[0]) {
        continue;
      }
      e->need_pwd = 1;
      e->pause = 1;
      e->arc_split_resume = 0;
      /* 运行中的分卷还要置 cancel，分片传输才会立刻停；worker 先走 pause
       * 分支落 DL_PAUSED 并保留 .part（与 dl_pause 一致）。 */
      if(e->state == DL_RUNNING) {
        e->cancel = 1;
      }
      snprintf(e->err, sizeof(e->err), "%s",
               (msg && msg[0]) ? msg : "压缩包已加密，请输入密码");
      if(e->state == DL_QUEUED) {
        e->state = DL_PAUSED;
      }
    }
  } else if(!t->pwd[0]) {
    t->need_pwd = 1;
    t->pause = 1;
    snprintf(t->err, sizeof(t->err), "%s",
             (msg && msg[0]) ? msg : "压缩包已加密，请输入密码");
  }
  pthread_mutex_unlock(&g_lock);
}

/* helper 任务号：同一进程内递增，跨重启用时间高位区分；完成后发送 ACK_TASK
 * 释放 helper 侧任务记录。 */
static unsigned long long
archive_job_id(void) {
  static unsigned long long seq;

  seq++;
  return ((unsigned long long)time(NULL) << 20) ^ (seq & 0xfffffULL);
}

/* 在解压目录下递归找最大的 .pkg/.fpkg（跳过符号链接，限制深度），供 helper
 * 解压完成（或预检未能列出包内文件、如 RAR 头加密）后定位安装目标。 */
static int
find_largest_pkg_rec(const char *root, const char *rel, int depth, char *best_rel,
                     size_t relcap, long long *best_size) {
  char dirpath[1400];
  DIR *d;
  struct dirent *de;

  if(depth > 8) {
    return 0;
  }
  if(rel[0]) {
    if(snprintf(dirpath, sizeof(dirpath), "%s/%s", root, rel) >=
       (int)sizeof(dirpath)) {
      return 0;
    }
  } else if(snprintf(dirpath, sizeof(dirpath), "%s", root) >=
            (int)sizeof(dirpath)) {
    return 0;
  }
  d = opendir(dirpath);
  if(!d) {
    return -1;
  }
  while((de = readdir(d)) != NULL) {
    char child_rel[384];
    char full[1800];
    struct stat st;
    int n;

    if(!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
      continue;
    }
    if(rel[0]) {
      n = snprintf(child_rel, sizeof(child_rel), "%s/%s", rel, de->d_name);
    } else {
      n = snprintf(child_rel, sizeof(child_rel), "%s", de->d_name);
    }
    if(n <= 0 || (size_t)n >= sizeof(child_rel)) {
      continue;
    }
    if(snprintf(full, sizeof(full), "%s/%s", root, child_rel) >=
       (int)sizeof(full)) {
      continue;
    }
    if(lstat(full, &st) != 0 || S_ISLNK(st.st_mode)) {
      continue;
    }
    if(S_ISDIR(st.st_mode)) {
      (void)find_largest_pkg_rec(root, child_rel, depth + 1, best_rel, relcap,
                                 best_size);
      continue;
    }
    if(!S_ISREG(st.st_mode) || st.st_size <= 0 ||
       !inst_pkg_name(de->d_name)) {
      continue;
    }
    if((long long)st.st_size > *best_size) {
      *best_size = (long long)st.st_size;
      snprintf(best_rel, relcap, "%s", child_rel);
    }
  }
  closedir(d);
  return 0;
}

static int
find_largest_pkg(const char *root, char *rel, size_t relcap,
                 long long *size) {
  if(relcap) {
    rel[0] = 0;
  }
  *size = 0;
  if(!root || !rel || !relcap) {
    return -1;
  }
  (void)find_largest_pkg_rec(root, "", 0, rel, relcap, size);
  return rel[0] ? 0 : -1;
}

/* 0.24.0 分卷组峰值空间预检：下载前把整组各卷的直链/大小取齐，再用 HTTP Range
 * 逐卷扫 RAR 文件头累计解压产物，按“剩余分卷 + 全部分卷解压产物 + 32 MiB”与
 * 下载目录可用空间比较。空间不足时整组暂停，腾出空间后点继续会重新检查。 */
typedef struct {
  char name[512];
  char url[QUARK_URL_MAX];
  char fid[QUARK_FID_MAX];
  char srcpath[BD_PATH_MAX];
  int src;
  int self;
  long long total;
} split_vol_ref;

/* 整组暂停（保留 .part）并清掉 arc_space_checked，恢复后重新做空间预检。 */
static void
arc_split_pause_space(dl_task *t, const char *msg) {
  arc_split_info me;
  int i;

  if(!t || !t->id) {
    return;
  }
  pthread_mutex_lock(&g_lock);
  if(arc_split_detect_locked(t, &me)) {
    for(i = 0; i < g_count; i++) {
      dl_task *e = &g_task[i];

      if(!e->id || strcmp(e->dir, t->dir) != 0) {
        continue;
      }
      if(!arc_split_same_group(&me, e->name, NULL)) {
        continue;
      }
      if(e->state == DL_DONE || e->state == DL_INSTALLED ||
         e->state == DL_CANCELED || e->state == DL_FAILED) {
        continue;
      }
      e->arc_space_checked = 0;
      e->arc_space_pause = 1;
      e->pause = 1;
      e->arc_split_resume = 0;
      if(e->state == DL_RUNNING) {
        e->cancel = 1;
      }
      snprintf(e->err, sizeof(e->err), "%s", msg);
      if(e->state == DL_QUEUED) {
        e->state = DL_PAUSED;
      }
    }
  } else {
    t->arc_space_checked = 0;
    t->arc_space_pause = 1;
    t->pause = 1;
    if(t->state == DL_RUNNING) {
      t->cancel = 1;
    }
    snprintf(t->err, sizeof(t->err), "%s", msg);
  }
  pthread_mutex_unlock(&g_lock);
}

/* 返回 1 继续下载（通过或跳过预检）；-2 空间不足整组已暂停。 */
static int
dl_split_space_preflight(dl_task *t, long long own_total, const char *hdrs,
                         const char *ua, int scan_rar,
                         const rar_pkg_info *own_info, int own_info_ok) {
  split_vol_ref *vols = NULL;
  dl_task *tmp = NULL;
  arc_split_info me;
  int nvols = 0;
  int i;
  int scan_ok = 1;
  int any_encrypted = 0;
  long long remain = 0;
  long long unp = 0;
  long long max_pkg = 0;
  long long free_b;
  long long need;
  int k;
  char why[220];

  if(!t || !t->id) {
    return 1;
  }
  why[0] = 0;
  pthread_mutex_lock(&g_lock);
  if(t->arc_space_checked || !arc_split_detect_locked(t, &me)) {
    pthread_mutex_unlock(&g_lock);
    return 1;
  }
  for(i = 0; i < g_count; i++) {
    dl_task *e = &g_task[i];

    if(!e->id || strcmp(e->dir, t->dir) != 0) {
      continue;
    }
    if(!arc_split_same_group(&me, e->name, NULL)) {
      continue;
    }
    if(e->arc_space_checked) {
      pthread_mutex_unlock(&g_lock);
      return 1;
    }
  }
  vols = (split_vol_ref *)calloc((size_t)DL_MAX, sizeof(*vols));
  if(!vols) {
    pthread_mutex_unlock(&g_lock);
    return 1;
  }
  for(i = 0; i < g_count && nvols < DL_MAX; i++) {
    dl_task *e = &g_task[i];
    split_vol_ref *v;

    if(!e->id || strcmp(e->dir, t->dir) != 0) {
      continue;
    }
    if(!arc_split_same_group(&me, e->name, NULL)) {
      continue;
    }
    v = &vols[nvols++];
    snprintf(v->name, sizeof(v->name), "%s", e->name);
    snprintf(v->url, sizeof(v->url), "%s", e->url);
    snprintf(v->fid, sizeof(v->fid), "%s", e->fid);
    snprintf(v->srcpath, sizeof(v->srcpath), "%s", e->srcpath);
    v->src = task_src(e);
    v->self = (e == t);
    v->total = e->total;
    e->arc_space_checked = 1;
  }
  pthread_mutex_unlock(&g_lock);
  if(nvols < 2) {
    free(vols);
    return 1;
  }
  tmp = (dl_task *)calloc(1, sizeof(*tmp));
  if(!tmp) {
    free(vols);
    return 1;
  }

  for(i = 0; i < nvols; i++) {
    split_vol_ref *v = &vols[i];
    char vhdrs[QUARK_COOKIE_MAX + 96];
    const char *vua;
    char fresh[QUARK_URL_MAX];
    char qerr[300];
    char final[1024];
    char part[1024];
    struct stat st;
    long long present = 0;
    long long vtotal = v->total;

    if(t->cancel || t->pause) {
      scan_ok = 0;
      break;
    }
    memset(tmp, 0, sizeof(*tmp));
    snprintf(tmp->name, sizeof(tmp->name), "%s", v->name);
    snprintf(tmp->url, sizeof(tmp->url), "%s", v->url);
    snprintf(tmp->fid, sizeof(tmp->fid), "%s", v->fid);
    snprintf(tmp->srcpath, sizeof(tmp->srcpath), "%s", v->srcpath);
    tmp->src = v->src;

    if(v->self) {
      snprintf(vhdrs, sizeof(vhdrs), "%s", hdrs ? hdrs : "");
      vua = ua;
      if(own_total > 0) {
        vtotal = own_total;
      }
    } else {
      qerr[0] = 0;
      fresh[0] = 0;
      if(v->src == DL_SRC_BAIDU && v->srcpath[0]) {
        int dlna = 0;
        int classic = 0;

        if(bd_mint_link(tmp, &dlna, &classic, qerr, sizeof(qerr)) != 0) {
          scan_ok = 0;
          snprintf(why, sizeof(why), "分卷 %s 取直链失败（%.80s）", v->name,
                   qerr[0] ? qerr : "百度接口失败");
          break;
        }
      } else if(v->fid[0]) {
        if(quark_direct_fresh(v->fid, fresh, sizeof(fresh), qerr,
                              sizeof(qerr))) {
          scan_ok = 0;
          snprintf(why, sizeof(why), "分卷 %s 取直链失败（%.80s）", v->name,
                   qerr[0] ? qerr : "夸克接口失败");
          break;
        }
        snprintf(tmp->url, sizeof(tmp->url), "%s", fresh);
        dl_set_cookie(quark_download_cookie());
      } else if(!tmp->url[0]) {
        scan_ok = 0;
        snprintf(why, sizeof(why), "分卷 %s 没有可用直链", v->name);
        break;
      }
      vua = task_ua(tmp);
      hdr_snapshot_for(tmp, vhdrs, sizeof(vhdrs));
    }

    if(vtotal <= 0) {
      long long pt = -1;

      if(dl_probe_total(tmp, vhdrs, vua, &pt) < 0 || pt <= 0) {
        scan_ok = 0;
        snprintf(why, sizeof(why), "分卷 %s 取大小失败（%.80s）", v->name,
                 tmp->err[0] ? tmp->err : "Range 探测失败");
        break;
      }
      vtotal = pt;
    }
    if(vtotal > 0) {
      /* 0.25.0：记下每卷大小供 7z 分卷流式解压使用。 */
      pthread_mutex_lock(&g_lock);
      for(k = 0; k < g_count; k++) {
        dl_task *e = &g_task[k];

        if(e->id && strcmp(e->dir, t->dir) == 0 &&
           arc_split_same_group(&me, e->name, NULL) &&
           strcmp(e->name, v->name) == 0) {
          e->arc_vol_size = vtotal;
          break;
        }
      }
      pthread_mutex_unlock(&g_lock);
    }
    if(path_join(final, sizeof(final), t->dir, v->name, "") == 0 &&
       stat(final, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
      present = (long long)st.st_size;
    } else if(path_join(part, sizeof(part), t->dir, v->name, ".part") == 0 &&
              stat(part, &st) == 0 && S_ISREG(st.st_mode) &&
              st.st_size > 0) {
      present = (long long)st.st_size;
    }
    remain += vtotal > present ? vtotal - present : 0;

    if(scan_rar) {
      rar_pkg_info vinfo;
      char rsn[160];
      int src_rc;

      memset(&vinfo, 0, sizeof(vinfo));
      rsn[0] = 0;
      if(v->self && own_info && own_info_ok) {
        vinfo = *own_info;
        src_rc = RAR_PICK_OK;
      } else {
        zip_http_rd rd;

        memset(&rd, 0, sizeof(rd));
        rd.url = tmp->url;
        rd.hdrs = vhdrs[0] ? vhdrs : NULL;
        rd.ua = vua;
        rd.cancel = &t->cancel;
        src_rc = rar_split_scan_volume(zip_http_range_read, &rd, vtotal,
                                       &vinfo, rsn, sizeof(rsn));
      }
      if(src_rc != RAR_PICK_OK) {
        scan_ok = 0;
        snprintf(why, sizeof(why), "分卷 %s 头部扫描失败（%.80s）", v->name,
                 rsn[0] ? rsn : (t->cancel ? "已取消" : "读取失败"));
        break;
      }
      if(vinfo.all_unp_size > 0) {
        unp += vinfo.all_unp_size;
      }
      if(vinfo.pkg_size > max_pkg) {
        max_pkg = vinfo.pkg_size;
      }
      if(vinfo.any_encrypted) {
        any_encrypted = 1;
      }
    }
  }
  free(tmp);

  if(!scan_ok || t->cancel || t->pause) {
    if(why[0]) {
      boot_trace("下载完成后安装（分卷）%s：跳过分卷峰值空间预检（%s）；"
                 "空间不足仍会在解压时由 helper 报错",
                 t->name, why);
    }
    /* 预检没做成：清掉标记，下次重试/恢复还能再查一次。 */
    pthread_mutex_lock(&g_lock);
    for(i = 0; i < g_count; i++) {
      dl_task *e = &g_task[i];

      if(!e->id || strcmp(e->dir, t->dir) != 0) {
        continue;
      }
      if(!arc_split_same_group(&me, e->name, NULL)) {
        continue;
      }
      e->arc_space_checked = 0;
    }
    pthread_mutex_unlock(&g_lock);
    free(vols);
    return 1;
  }

  if(scan_rar && unp < max_pkg) {
    unp = max_pkg;
  }
  need = remain + unp + (32LL << 20);
  free_b = disk_free(t->dir);
  if(free_b >= 0 && need > free_b) {
    char msg[140];

    snprintf(msg, sizeof(msg),
             "空间不足：分卷先完整下载再全量解压约需 %lld MiB（可用 %lld MiB），"
             "腾出空间后点继续",
             need >> 20, free_b >> 20);
    boot_trace("下载完成后安装（分卷）%s：空间不足，%d 卷峰值约需 %lld MiB"
               "（剩余分卷 %lld + 解压产物 %lld%s + 余量 32），可用 %lld MiB，"
               "整组暂停等待腾出空间",
               t->name, nvols, need >> 20, remain >> 20, unp >> 20,
               scan_rar ? (any_encrypted ? "（加密条目未计入）" : "")
                        : "（非 RAR 分卷未计入）",
               free_b >> 20);
    arc_split_pause_space(t, msg);
    free(vols);
    return -2;
  }
  boot_trace("下载完成后安装（分卷）%s：峰值空间预检通过，%d 卷约需 %lld MiB"
             "（剩余分卷 %lld + 解压产物 %lld%s + 余量 32），可用 %lld MiB",
             t->name, nvols, need >> 20, remain >> 20, unp >> 20,
             scan_rar ? (any_encrypted ? "（加密条目未计入）" : "")
                      : "（非 RAR 分卷未计入）",
             free_b >= 0 ? (free_b >> 20) : -1);
  free(vols);
  return 1;
}

/* 0.26.0：分卷 ZIP 下载前加密预检。读末卷（WinZip 分卷的 .zip / 数字分卷的
 * .00N）尾部 EOCD 与中央目录标志位；发现加密且尚无密码时整组暂停要求先输入
 * 密码（与 RAR 分卷预检一致），不再等整组下载完才由 helper 报需要密码。
 * 返回 1 继续（未加密/已提供密码/无法判定），-2 已暂停等待密码。 */
static int
dl_split_zip_preflight(dl_task *t, const char *hdrs, const char *ua) {
  arc_split_info me;
  dl_task *tmp = NULL;
  zip_http_rd rd;
  char reason[160];
  char vhdrs[QUARK_COOKIE_MAX + 96];
  const char *vua = ua;
  char fresh[QUARK_URL_MAX];
  char qerr[300];
  char end_name[512];
  long long vend = 0;
  int maxnum = -1;
  int endnum;
  int self = 0;
  int i;
  int enc = 0;
  int zrc;

  if(!t || !t->id || !t->name[0] || !arc_split_parse_name(t->name, &me)) {
    return 1;
  }
  if(t->pwd[0] || !arc_split_is_zip_kind(&me)) {
    return 1;
  }
  tmp = (dl_task *)calloc(1, sizeof(*tmp));
  if(!tmp) {
    return 1;
  }
  end_name[0] = 0;
  reason[0] = 0;
  pthread_mutex_lock(&g_lock);
  if(!arc_split_detect_locked(t, &me)) {
    pthread_mutex_unlock(&g_lock);
    free(tmp);
    return 1;
  }
  for(i = 0; i < g_count; i++) {
    dl_task *e = &g_task[i];
    arc_split_info it;

    if(!e->id || strcmp(e->dir, t->dir) != 0) {
      continue;
    }
    if(!arc_split_same_group(&me, e->name, &it)) {
      continue;
    }
    if(it.number > maxnum) {
      maxnum = it.number;
    }
  }
  if(me.kind == ARC_SPLIT_ZIP) {
    endnum = 0; /* WinZip 分卷 ZIP 的末卷 .zip（中央目录在它这里） */
    if(maxnum < 1) {
      pthread_mutex_unlock(&g_lock);
      free(tmp);
      return 1;
    }
  } else {
    endnum = maxnum; /* 数字分卷的末卷 .00N */
  }
  if(endnum < 0) {
    pthread_mutex_unlock(&g_lock);
    free(tmp);
    return 1;
  }
  for(i = 0; i < g_count; i++) {
    dl_task *e = &g_task[i];
    arc_split_info it;

    if(!e->id || strcmp(e->dir, t->dir) != 0) {
      continue;
    }
    if(!arc_split_same_group(&me, e->name, &it) || it.number != endnum) {
      continue;
    }
    snprintf(tmp->name, sizeof(tmp->name), "%s", e->name);
    snprintf(tmp->url, sizeof(tmp->url), "%s", e->url);
    snprintf(tmp->fid, sizeof(tmp->fid), "%s", e->fid);
    snprintf(tmp->srcpath, sizeof(tmp->srcpath), "%s", e->srcpath);
    tmp->src = task_src(e);
    self = (e == t);
    vend = e->arc_vol_size > 0 ? e->arc_vol_size :
           (e->total > 0 ? e->total : 0);
    break;
  }
  if(tmp->name[0]) {
    snprintf(end_name, sizeof(end_name), "%s", tmp->name);
  }
  pthread_mutex_unlock(&g_lock);
  if(!tmp->name[0]) {
    free(tmp);
    return 1;
  }
  if(self) {
    snprintf(vhdrs, sizeof(vhdrs), "%s", hdrs ? hdrs : "");
    if(t->total > 0) {
      vend = t->total;
    }
  } else {
    qerr[0] = 0;
    fresh[0] = 0;
    if(tmp->src == DL_SRC_BAIDU && tmp->srcpath[0]) {
      int dlna = 0;
      int classic = 0;

      if(bd_mint_link(tmp, &dlna, &classic, qerr, sizeof(qerr)) != 0) {
        boot_trace("下载完成后安装（分卷）%s：分卷 ZIP 加密预检跳过（末卷 %s "
                   "取直链失败：%.80s）",
                   t->name, end_name, qerr[0] ? qerr : "百度接口失败");
        free(tmp);
        return 1;
      }
    } else if(tmp->fid[0]) {
      if(quark_direct_fresh(tmp->fid, fresh, sizeof(fresh), qerr,
                            sizeof(qerr))) {
        boot_trace("下载完成后安装（分卷）%s：分卷 ZIP 加密预检跳过（末卷 %s "
                   "取直链失败：%.80s）",
                   t->name, end_name, qerr[0] ? qerr : "夸克接口失败");
        free(tmp);
        return 1;
      }
      snprintf(tmp->url, sizeof(tmp->url), "%s", fresh);
      dl_set_cookie(quark_download_cookie());
    } else if(!tmp->url[0]) {
      free(tmp);
      return 1;
    }
    vua = task_ua(tmp);
    hdr_snapshot_for(tmp, vhdrs, sizeof(vhdrs));
  }
  if(vend <= 0) {
    long long pt = -1;

    if(dl_probe_total(tmp, vhdrs, vua, &pt) < 0 || pt <= 0) {
      boot_trace("下载完成后安装（分卷）%s：分卷 ZIP 加密预检跳过（末卷 %s "
                 "取大小失败）",
                 t->name, end_name);
      free(tmp);
      return 1;
    }
    vend = pt;
  }
  memset(&rd, 0, sizeof(rd));
  rd.url = tmp->url;
  rd.hdrs = vhdrs[0] ? vhdrs : NULL;
  rd.ua = vua;
  rd.cancel = &t->cancel;
  zrc = zip_split_tail_encrypted(zip_http_range_read, &rd, vend, &enc, reason,
                                 sizeof(reason));
  free(tmp);
  if(t->cancel) {
    return -2;
  }
  if(zrc == 1 && enc) {
    arc_split_mark_need_pwd(t, "压缩包已加密，请输入密码");
    boot_trace("下载完成后安装（分卷）%s：预检末卷 %s 中央目录发现加密条目，"
               "下载前暂停等待输入密码",
               t->name, end_name);
    return -2;
  }
  if(zrc == 1) {
    boot_trace("下载完成后安装（分卷）%s：预检末卷 %s 中央目录未发现加密，继续下载",
               t->name, end_name);
  } else if(zrc == 0) {
    boot_trace("下载完成后安装（分卷）%s：无法在下载前判定加密（%s），"
               "由流式解压按需要求密码",
               t->name, reason[0] ? reason : "未知原因");
  } else {
    boot_trace("下载完成后安装（分卷）%s：读取末卷 %s 尾部失败（%s），"
               "跳过加密预检",
               t->name, end_name, rd.net_fail ? "网络错误" : "Range 读取失败");
  }
  return 1;
}

/* 0.17.9：分卷 RAR 下载前预检。只读当前卷头（HTTP Range），识别：
 * - 头/文件名加密（RAR4 MHD_PASSWORD / RAR5 Crypt 头）或任一文件条目加密：
 *   还没有密码时暂停整组并要求先输入密码，输入后再下载；
 * - 本卷上的 pkg 条目（名称/解压大小）用于日志；
 * - 非 RAR 分卷（.7z.001/.zip.001）或本卷未出现 pkg 头时只记日志不阻塞，
 *   避免跨卷条目被误判为无 pkg。
 * 返回 1 继续下载；-2 暂停（等待密码或用户暂停/取消）；-1 网络错误可重试。 */
static int
dl_split_preflight(dl_task *t, long long total, int can_range, const char *hdrs,
                   const char *ua) {
  zip_http_rd rd;
  rar_pkg_info sinfo;
  char sreason[220];
  int sprc;

  if(!can_range) {
    boot_trace("下载完成后安装（分卷）%s：服务端不支持 Range，跳过下载前头部"
               "预检，先完整下载", t->name);
    return 1;
  }
  if(!rar_name_is_rar(t->name)) {
    int zrc;

    boot_trace("下载完成后安装（分卷）%s：非 RAR 分卷（%s），跳过 RAR 头部预检，"
               "下载后由 wfm-7zip-helper 解压", t->name, t->name);
    if(dl_split_space_preflight(t, total, hdrs, ua, 0, NULL, 0) != 1) {
      return -2;
    }
    /* 0.26.0：分卷 ZIP 在下载前读末卷中央目录判定是否加密，加密且无密码时
     * 第一阶段（末卷）就暂停要求输入密码，不必等整组下完由 helper 报错。 */
    zrc = dl_split_zip_preflight(t, hdrs, ua);
    if(zrc != 1) {
      return zrc;
    }
    return 1;
  }
  memset(&rd, 0, sizeof(rd));
  rd.url = t->url;
  rd.hdrs = (hdrs && hdrs[0]) ? hdrs : NULL;
  rd.ua = ua;
  rd.cancel = &t->cancel;
  memset(&sinfo, 0, sizeof(sinfo));
  sreason[0] = 0;
  sprc = rar_split_pick_pkg(zip_http_range_read, &rd, total, &sinfo,
                            sreason, sizeof(sreason));
  if(t->cancel || t->pause) {
    return -2;
  }
  if(rd.net_fail) {
    snprintf(t->err, sizeof(t->err), "预读分卷头部失败（网络错误）");
    return -1;
  }
  if(sprc == RAR_PICK_ERR && sreason[0] && strstr(sreason, "加密") != NULL) {
    if(!t->pwd[0]) {
      arc_split_mark_need_pwd(t, "压缩包已加密（文件名/头加密），请输入密码");
      boot_trace("下载完成后安装（分卷）%s：预检发现加密头，下载前暂停等待"
                 "输入密码",
                 t->name);
      return -2;
    }
    boot_trace("下载完成后安装（分卷）%s：预检发现加密头，密码已提供，继续下载",
               t->name);
    goto split_space;
  }
  if(sprc == RAR_PICK_OK && (sinfo.encrypted || sinfo.any_encrypted)) {
    if(!t->pwd[0]) {
      arc_split_mark_need_pwd(t, "压缩包已加密，请输入密码");
      boot_trace("下载完成后安装（分卷）%s：预检发现加密条目（%s），下载前暂停"
                 "等待输入密码",
                 t->name, sinfo.pkg_name[0] ? sinfo.pkg_name : "压缩包内文件");
      return -2;
    }
    boot_trace("下载完成后安装（分卷）%s：预检发现加密条目，密码已提供，继续下载",
               t->name);
    goto split_space;
  }
  if(sprc == RAR_PICK_OK) {
    boot_trace("下载完成后安装（分卷）%s：预检到本卷 pkg %s（解压 %lld 字节，"
               "m%d%s），先完整下载，完成后由 wfm-7zip-helper 从首卷解压",
               t->name, sinfo.pkg_name, sinfo.pkg_size, sinfo.method,
               sinfo.split ? " 跨卷分片" : "");
  } else {
    boot_trace("下载完成后安装（分卷）%s：下载前预检未在本卷发现 pkg 头（%s），"
               "按分卷下载，完成后由 wfm-7zip-helper 从首卷解压",
               t->name, sreason[0] ? sreason : "无");
  }
split_space:
  if(dl_split_space_preflight(t, total, hdrs, ua, 1, &sinfo,
                              sprc == RAR_PICK_OK) != 1) {
    return -2;
  }
  return 1;
}

/* 0.17.5「下载完成后安装」勾选后的压缩包流程（.rar / .zip）：默认先完整
 * 下载（普通下载引擎，多连接 + Range 断点续传）→ 本地全量解压 → 删除原压缩
 * 包 → 安装最大 pkg。0.22.0 安装方式二选一（都不选则不自动安装，不会进来）：
 *  - 自动选择：单卷存储模式（m0、未加密、非固实、pkg 连续存放）包达到分片
 *    下限且支持 Range 时走 dl_archive_store_stream 偏移映射边下边装；包太小
 *    或服务端不支持 Range 时完整下载后按偏移映射直装内嵌 pkg；
 *  - 先下后装：单卷存储模式包一律完整下载后按偏移映射直装内嵌 pkg（不解压）。
 * 原压缩包（及直装时是否删除）由「省空间」开关决定：压缩包解压后总会删除
 * 原压缩包，偏移映射直装/边下边装在省空间开启时于安装数据拉完后删除原压缩包。
 * 本函数只在下载前做轻量预检（读 ZIP 中央目录 / RAR 头块，不拉整包）：包内
 * 无 pkg 不阻断（0.24.0 起按普通文件下载，不解压不安装，原压缩包保留）；最大
 * pkg 加密/分卷/超字典上限等明确暂停；并按「剩余压缩包 + 全部解压产物 + 余量」
 * 一次性检查磁盘峰值（存储直装只算剩余压缩包）。
 * 返回值：1 转普通下载（正常路径，走完由 worker 调 dl_archive_after_finish 本地
 * 解压并安装，或按 arc_store_direct 偏移映射直装）；-1 可重试网络失败；
 * -2 暂停/取消；-3 永久失败（不支持/空间不足）。 */
static int
dl_archive_after_attempt(dl_task *t, int fd, long long have, long long total,
                         int can_range, const char *hdrs, const char *ua,
                         const char *part, const char *final) {
  int is_zip = zip_name_is_zip(t->name);
  rar_pkg_info info;
  char reason[220];
  int prc = RAR_PICK_ERR;
  int net_fail = 0;
  int helper_only = 0;
  int helper_ok = 0;
  int store_direct = 0;
  int store_stream = 0;
  char herr[220];
  zip_http_rd rd;
  zip_arc_entry *entries = NULL;
  int entry_count = 0;
  int i;

  memset(&info, 0, sizeof(info));
  reason[0] = 0;
  herr[0] = 0;

  if(t->cancel || t->pause) {
    close(fd);
    return -2;
  }
  /* 0.17.8：分卷压缩包先核对队列里的同组分卷是否齐全（RAR .partNN / 旧式
   * .rar+.rNN / 7-Zip 等 .NNN）。齐全后先做下载前头部预检（0.17.9：RAR
   * 加密头/加密条目在下载前要求输入密码），再完整下载，完成后由 helper
   * 从首卷开始解压；不做整包 pkg 本地扫描（条目跨卷，内置扫描器不支持）。 */
  if(arc_split_detect(t, NULL)) {
    char serr[220];
    int scnt = 0;
    int grc;
    int pf;

    usleep(150000); /* 同一批 add 可能还在把其余分卷入队 */
    grc = arc_split_check(t, serr, sizeof(serr), NULL, 0, &scnt);
    if(grc == 1) {
      t->arc_split = 1;
      t->arc_needs_helper = 1;
      t->err[0] = 0;
      boot_trace("下载完成后安装（分卷）%s：队列中 %d 卷齐全，先做下载前预检，"
                 "再由 wfm-7zip-helper 从首卷解压",
                 t->name, scnt);
      pf = dl_split_preflight(t, total, can_range, hdrs, ua);
      if(pf != 1) {
        close(fd);
        if(have == 0) {
          unlink(part);
        }
        prune_empty_parents(t);
        return pf;
      }
      return 1;
    }
    if(grc < 0) {
      close(fd);
      if(have == 0) {
        unlink(part);
      }
      prune_empty_parents(t);
      t->pause = 1;
      snprintf(t->err, sizeof(t->err), "%.110s",
               serr[0] ? serr : "分卷不齐，请检查队列中的分卷");
      boot_trace("下载完成后安装（分卷）%s：分卷不齐，任务已暂停（%s）",
                 t->name, t->err);
      return -2;
    }
  }
  if(!can_range) {
    boot_trace("下载完成后安装（压缩包）%s：服务端不支持 Range，无法预检 pkg，"
               "先完整下载再本地解压", t->name);
    return 1;
  }

  memset(&rd, 0, sizeof(rd));
  rd.url = t->url;
  rd.hdrs = (hdrs && hdrs[0]) ? hdrs : NULL;
  rd.ua = ua;
  rd.cancel = &t->cancel;
  if(is_zip) {
    prc = zip_pick_pkg(zip_http_range_read, &rd, total, &info, &entries,
                       &entry_count, reason, sizeof(reason));
  } else {
    prc = rar_pick_pkg(zip_http_range_read, &rd, total, &info, reason,
                       sizeof(reason));
  }
  net_fail = rd.net_fail;
  if(t->pause) {
    free(entries);
    close(fd);
    if(have == 0) {
      unlink(part);
    }
    prune_empty_parents(t);
    snprintf(t->err, sizeof(t->err), "已暂停");
    return -2;
  }
  if(t->cancel) {
    free(entries);
    close(fd);
    return -2;
  }
  if(prc == RAR_PICK_NOPKG) {
    free(entries);
    entries = NULL;
    /* 0.24.0：包内没有 pkg 不应阻断下载。勾选自动安装只表示“有 pkg 时解压安装”，
     * 无 pkg 就按普通文件完整下载、不解压不安装、原压缩包保留；以前这里暂停，
     * 点继续后重新预检又暂停，任务永远下不了。 */
    t->archive_after = 0;
    t->arc_needs_helper = 0;
    t->arc_store_direct = 0;
    t->arc_data_off = 0;
    t->arc_pkg_rel[0] = 0;
    t->arc_pkg_size = 0;
    boot_trace("下载完成后安装（压缩包）%s：预检确认包内无 .pkg/.fpkg，按普通文件"
               "下载（不解压、不自动安装，原压缩包保留）",
               t->name);
    return 1;
  }
  if(prc != RAR_PICK_OK) {
    int enc_hdr = 0;

    free(entries);
    entries = NULL;
    if(net_fail) {
      close(fd);
      snprintf(t->err, sizeof(t->err), "预读压缩包失败（网络错误）");
      return -1;
    }
    /* 0.17.8：旧式分卷 base.rar 的主头会声明分卷；若队列已有同组 .r00 等，
     * 上面应已按分卷处理。这里兜底等批次入队后重新判断：齐全则走分卷下载，
     * 缺卷直接暂停并提示缺少分卷。 */
    if(reason[0] && strstr(reason, "分卷") != NULL) {
      char serr[220];
      int scnt = 0;
      int grc;
      int pf;

      usleep(150000);
      if(arc_split_detect(t, NULL)) {
        grc = arc_split_check(t, serr, sizeof(serr), NULL, 0, &scnt);
        if(grc == 1) {
          t->arc_split = 1;
          t->arc_needs_helper = 1;
          t->err[0] = 0;
          boot_trace("下载完成后安装（分卷）%s：队列中 %d 卷齐全，先做下载前预检，"
                     "再由 wfm-7zip-helper 从首卷解压",
                     t->name, scnt);
          pf = dl_split_preflight(t, total, can_range, hdrs, ua);
          if(pf != 1) {
            close(fd);
            if(have == 0) {
              unlink(part);
            }
            prune_empty_parents(t);
            return pf;
          }
          return 1;
        }
        if(grc < 0) {
          close(fd);
          if(have == 0) {
            unlink(part);
          }
          prune_empty_parents(t);
          t->pause = 1;
          snprintf(t->err, sizeof(t->err), "%.110s",
                   serr[0] ? serr : "分卷不齐，请检查队列中的分卷");
          boot_trace("下载完成后安装（分卷）%s：分卷不齐，任务已暂停（%s）",
                     t->name, t->err);
          return -2;
        }
      }
      if(zip_name_is_zip(t->name)) {
        close(fd);
        if(have == 0) {
          unlink(part);
        }
        prune_empty_parents(t);
        t->pause = 1;
        snprintf(t->err, sizeof(t->err),
                 "分卷 ZIP 不完整：请把同名的 .z01/.z02… 分卷与 .zip 一起加入队列");
        boot_trace("下载完成后安装（压缩包）%s：分卷 ZIP 缺 .z01/.z02 等分卷，"
                   "任务已暂停",
                   t->name);
        return -2;
      }
      close(fd);
      if(have == 0) {
        unlink(part);
      }
      prune_empty_parents(t);
      t->pause = 1;
      snprintf(t->err, sizeof(t->err),
               "分卷不齐：队列缺少后续分卷（.r00 等），请把全部分卷加入队列");
      boot_trace("下载完成后安装（分卷）%s：队列缺少后续分卷，任务已暂停",
                 t->name);
      return -2;
    }
    /* 0.17.6：RAR 头/文件名校验失败（RAR4 主头加密或 RAR5 Crypt 头）无法在
     * 本地列出条目，改为输入密码后整体交给 wfm-7zip-helper 解压，解压完成
     * 再扫描目录找最大 pkg。 */
    enc_hdr = reason[0] && (strstr(reason, "头加密") != NULL ||
                            strstr(reason, "加密文件名") != NULL);
    if(enc_hdr) {
      if(!t->pwd[0]) {
        close(fd);
        if(have == 0) {
          unlink(part);
        }
        prune_empty_parents(t);
        t->need_pwd = 1;
        t->pause = 1;
        snprintf(t->err, sizeof(t->err),
                 "压缩包已加密（文件名/头加密），请输入密码");
        boot_trace("下载完成后安装（压缩包）%s：文件名/头加密，等待输入密码",
                   t->name);
        return -2;
      }
      if(wfm_helper_ensure(herr, sizeof(herr)) != 0) {
        close(fd);
        if(have == 0) {
          unlink(part);
        }
        prune_empty_parents(t);
        t->pause = 1;
        snprintf(t->err, sizeof(t->err),
                 "压缩包已加密，需要 wfm-7zip-helper：%.80s",
                 herr[0] ? herr : "不可用");
        boot_trace("下载完成后安装（压缩包）%s：加密包需要 helper，启动失败：%s",
                   t->name, herr[0] ? herr : "不可用");
        return -2;
      }
      helper_only = 1;
      helper_ok = 1;
      t->arc_needs_helper = 1;
      boot_trace("下载完成后安装（压缩包）%s：wfm-7zip-helper 已就绪（%s）",
                 t->name, wfm_helper_elf_found()[0] ? wfm_helper_elf_found()
                                                     : "已在运行");
      t->arc_pkg_rel[0] = 0;
      t->arc_pkg_size = 0;
      info.pkg_size = 0;
      info.all_unp_size = 0;
      prc = RAR_PICK_OK;
      boot_trace("下载完成后安装（压缩包）%s：文件名/头加密，密码已提供，"
                 "下载后由 wfm-7zip-helper 全量解压并扫描最大 pkg",
                 t->name);
    } else {
      close(fd);
      if(have == 0) {
        unlink(part);
      }
      prune_empty_parents(t);
      t->pause = 1;
      snprintf(t->err, sizeof(t->err), "压缩包检测失败：%.90s",
               reason[0] ? reason : "不是支持的单个 ZIP/RAR");
      boot_trace("下载完成后安装（压缩包）%s：预检失败，任务已暂停（%s）",
                 t->name, reason[0] ? reason : "未知原因");
      return -2;
    }
  }

  if(!helper_only) {
    int hard_bad = 0;
    int need_helper = 0;
    char why[160];

    why[0] = 0;
    if(info.split) {
      hard_bad = 1;
      snprintf(why, sizeof(why), "pkg 跨卷分片");
    } else if(!info.pkg_rel[0]) {
      hard_bad = 1;
      snprintf(why, sizeof(why), "pkg 包内路径异常");
    } else if(!is_zip && info.dict_shift > RAR5_MAX_DICT_SHIFT) {
      hard_bad = 1;
      snprintf(why, sizeof(why), "RAR5 字典 %d MiB 超过解压上限 2048 MiB",
               info.dict_shift >= 3 ? (1 << (info.dict_shift - 3)) : 1);
    } else if(info.pkg_size <= 0 || info.pack_size <= 0) {
      hard_bad = 1;
      snprintf(why, sizeof(why), "pkg 头特性不支持或大小无效");
    } else if(info.encrypted || info.unsupported ||
              (is_zip && info.method != 0 && info.method != 8)) {
      need_helper = 1;
      if(info.encrypted) {
        snprintf(why, sizeof(why), "pkg 已加密");
      } else if(is_zip && info.method != 0 && info.method != 8) {
        snprintf(why, sizeof(why), "ZIP 压缩方式 m%d 需 helper", info.method);
      } else {
        snprintf(why, sizeof(why), "pkg 头特性需 helper");
      }
    }
    boot_trace("下载完成后安装（压缩包）%s：预检到最大 pkg %s（解压 %lld 字节，"
               "压缩数据 %lld 字节，m%d%s%s）",
               t->name, info.pkg_name, info.pkg_size, info.pack_size,
               info.method, info.encrypted ? " 加密" : "",
               info.split ? " 分卷" : "");
    if(hard_bad) {
      free(entries);
      close(fd);
      if(have == 0) {
        unlink(part);
      }
      prune_empty_parents(t);
      t->pause = 1;
      snprintf(t->err, sizeof(t->err), "压缩包内有pkg但无法解压：%.90s", why);
      boot_trace("下载完成后安装（压缩包）%s：内含 %s 但%s，任务已暂停",
                 t->name, info.pkg_name, why);
      return -2;
    }
    /* 0.17.6：加密包在预检阶段就要密码；用户输入后重新预检才继续下载。 */
    if(info.encrypted && !t->pwd[0]) {
      free(entries);
      close(fd);
      if(have == 0) {
        unlink(part);
      }
      prune_empty_parents(t);
      t->need_pwd = 1;
      t->pause = 1;
      snprintf(t->err, sizeof(t->err), "压缩包已加密，请输入密码");
      boot_trace("下载完成后安装（压缩包）%s：预检发现加密，等待输入密码",
                 t->name);
      return -2;
    }
    if(need_helper) {
      if(wfm_helper_ensure(herr, sizeof(herr)) != 0) {
        free(entries);
        close(fd);
        if(have == 0) {
          unlink(part);
        }
        prune_empty_parents(t);
        t->pause = 1;
        snprintf(t->err, sizeof(t->err),
                 "压缩包内有pkg但需要 wfm-7zip-helper：%.70s",
                 herr[0] ? herr : "不可用");
        boot_trace("下载完成后安装（压缩包）%s：%s，但 helper 启动失败：%s",
                   t->name, why, herr[0] ? herr : "不可用");
        return -2;
      }
      helper_ok = 1;
      t->arc_needs_helper = 1;
      boot_trace("下载完成后安装（压缩包）%s：wfm-7zip-helper 已就绪（%s）",
                 t->name, wfm_helper_elf_found()[0] ? wfm_helper_elf_found()
                                                     : "已在运行");
    }
    snprintf(t->arc_pkg_rel, sizeof(t->arc_pkg_rel), "%s", info.pkg_rel);
    t->arc_pkg_size = info.pkg_size;
  }

  /* 0.22.0：单卷、存储模式（m0、未加密、非固实、pkg 完整连续存放）的压缩包
   * 不走解压器，改以包内 pkg 的偏移映射直接安装：
   *   自动选择（auto_stream_on）+ 达到分片下限且支持 Range
   *                              → Path A 偏移映射边下边装（dl_archive_store_stream）；
   *   先下后装、包太小或不支持 Range
   *                              → 先完整下载，完成后由 worker 以同一偏移映射发起
   *                                安装（不解压，dl_store_direct_install）。
   * 是否删除原压缩包只看「省空间」：勾选时安装数据拉完后删除，未勾选保留。
   * 压缩模式（RAR m1–m5 / ZIP Deflate）、加密、分卷、pkg 跨卷保持门下的
   * 「完整下载 → wfm-7zip-helper 解压 → 安装最大 pkg」。不再做顺序流式解压。 */
  if(!helper_only && !t->arc_split && !info.encrypted && !info.unsupported &&
     !info.solid && info.method == 0 && info.pack_size == info.pkg_size &&
     info.pkg_size > 0 && info.pkg_rel[0] != 0 && info.data_off >= 0 &&
     info.pkg_size <= total - info.data_off) {
    store_direct = 1;
    t->arc_store_direct = 1;
    t->arc_data_off = info.data_off;
    if(auto_stream_on() && can_range && total >= SEG_MIN_BYTES) {
      store_stream = 1;
    }
  }

  /* 0.24.0 只自动安装基本游戏本体：单卷存储模式压缩包在预检阶段用 Range 读
   * 内嵌 pkg 头（包内偏移 info.data_off）判定类型与安装状态：
   *   - 非游戏本体（补丁/更新包、DLC、应用、其它）或基本游戏已安装 → 不偏移
   *     映射直装也不解压，按普通文件完整下载并保留原压缩包；
   *   - 读不到/解析不了 → 记 inst_no_stream，本次不发起边下边装，完整下载后由
   *     dl_store_direct_install 本地判定类型。 */
  if(store_direct && can_range) {
    char why[160];
    int dec = dl_pkg_decide_remote(t, hdrs, ua, info.data_off, info.pkg_size,
                                   why, sizeof(why));

    if(dec == DL_PKG_DECIDE_SKIP) {
      free(entries);
      entries = NULL;
      t->inst_skip = 1;
      snprintf(t->inst_skip_why, sizeof(t->inst_skip_why), "%.40s", why);
      t->arc_store_direct = 0;
      t->archive_after = 0;
      t->arc_needs_helper = 0;
      t->arc_data_off = 0;
      t->arc_pkg_rel[0] = 0;
      t->arc_pkg_size = 0;
      boot_trace("下载完成后安装（压缩包·存储）%s：%s，跳过自动安装"
                 "（只自动安装游戏本体；按普通文件下载，不解压，原压缩包保留）",
                 t->name, why);
      return 1;
    }
    if(dec == DL_PKG_DECIDE_DEFER) {
      t->inst_no_stream = 1;
      boot_trace("下载完成后安装（压缩包·存储）%s：%s，"
                 "本次不发起偏移映射边下边装，完整下载后本地判定类型",
                 t->name, why[0] ? why : "预读内嵌 pkg 头失败");
    } else {
      boot_trace("下载完成后安装（压缩包·存储）%s：%s，继续偏移映射边下边装",
                 t->name, why[0] ? why : "游戏本体未安装");
    }
  }

  /* 下载前一次性核对磁盘峰值。非存储直装路径：先完整下载再全量解压期间，
   * 原压缩包与全部解压产物同时存在（解压完才删原包）；解压总大小按全部非目录
   * 条目累计（ZIP 取预检条目表，RAR 取全包扫描累计），至少按最大 pkg 计。
   * helper 路径会解出加密条目，因此加密/非常规压缩方法的条目也计入。
   * 存储直装（边下边装或完整下载后偏移映射）不落盘解压产物，只需放得下剩余
   * 压缩包 + 32 MiB 余量。 */
  {
    long long all_unp = 0;
    long long free_b;
    long long remain;
    long long need;

    if(store_direct) {
      free(entries);
      entries = NULL;
      remain = total > have ? total - have : 0;
      need = remain + (32LL << 20);
      free_b = disk_free(t->dir);
      if(free_b >= 0 && need > free_b) {
        close(fd);
        if(have == 0) {
          unlink(part);
        }
        prune_empty_parents(t);
        snprintf(t->err, sizeof(t->err),
                 "空间不足：下载并保留原压缩包约需 %lld MiB", need >> 20);
        boot_trace("下载完成后安装（压缩包·存储）%s：空间不足，约需 %lld MiB"
                   "（剩余压缩包 %lld + 余量 32），可用 %lld MiB，任务失败",
                   t->name, need >> 20, remain >> 20, free_b >> 20);
        return -3;
      }
      boot_trace("下载完成后安装（压缩包·存储）%s：%s，不落盘解压产物"
                 "（预计峰值 %lld MiB = 剩余压缩包 %lld + 余量 32）",
                 t->name,
                 store_stream
                   ? (dl_stream_trim_enabled()
                        ? "自动选择：偏移映射边下边装，安装完成后删除原压缩包"
                        : "自动选择：偏移映射边下边装，保留原压缩包")
                   : (dl_stream_trim_enabled()
                        ? "完整下载后按偏移映射直接安装内嵌 pkg，"
                          "安装完成后删除原压缩包"
                        : "完整下载后按偏移映射直接安装内嵌 pkg，保留原压缩包"),
                 need >> 20, remain >> 20);
    } else {
      if(is_zip) {
        for(i = 0; i < entry_count; i++) {
          const zip_arc_entry *e = &entries[i];

          if(e->is_dir || e->file_size <= 0) {
            continue;
          }
          if(!helper_ok && (e->encrypted || e->unsupported)) {
            continue;
          }
          if(all_unp > (long long)0x7fffffffffffffffLL - e->file_size) {
            all_unp = (long long)0x7fffffffffffffffLL;
            break;
          }
          all_unp += e->file_size;
        }
      } else {
        all_unp = info.all_unp_size;
      }
      free(entries);
      entries = NULL;
      if(all_unp < info.pkg_size) {
        all_unp = info.pkg_size;
      }
      remain = total > have ? total - have : 0;
      need = remain + all_unp + (32LL << 20);
      free_b = disk_free(t->dir);
      if(free_b >= 0 && need > free_b) {
        close(fd);
        if(have == 0) {
          unlink(part);
        }
        prune_empty_parents(t);
        snprintf(t->err, sizeof(t->err),
                 "空间不足：先完整下载再全量解压约需 %lld MiB", need >> 20);
        boot_trace("下载完成后安装（压缩包）%s：空间不足，峰值约需 %lld MiB"
                   "（剩余压缩包 %lld + 全部解压产物 %lld + 余量 32），"
                   "可用 %lld MiB，任务失败（未开始下载）",
                   t->name, need >> 20, remain >> 20, all_unp >> 20,
                   free_b >> 20);
        return -3;
      }
      boot_trace("下载完成后安装（压缩包）%s：%s，完整下载后由 wfm-7zip-helper "
                 "解压安装（预计峰值 %lld MiB = 压缩包 %lld + 全部解压产物 %lld "
                 "+ 余量 32，普通下载支持断点续传）",
                 t->name,
                 info.method == 0 ? "存储模式但未满足边下边装条件" :
                                    "压缩模式（不走流式解压）",
                 need >> 20, remain >> 20, all_unp >> 20);
    }
  }
  if(store_stream) {
    int src = dl_archive_store_stream(t, fd, have, total, part, final, &info,
                                      is_zip);

    if(src != 1) {
      return src;
    }
    /* src == 1 目前不会走到这里（dl_archive_store_stream 下载完成即返回 0，
     * 由 worker 收尾）；保留普通下载兜底。 */
  }
  t->err[0] = 0;
  return 1;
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
  int had_part = 0;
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

  t->fallback_pkg[0] = 0;
  t->archive_after = 0;
  t->fallback_is_after = 0;
  t->arc_needs_helper = 0;
  t->arc_pkg_rel[0] = 0;
  t->arc_pkg_size = 0;
  t->arc_store_direct = 0;
  t->arc_data_off = 0;
  t->arc_split = 0;
  t->arc_split_ready = 0;
  t->arc_extracting = 0;
  t->arc_ex_done = 0;
  t->arc_ex_total = 0;
  t->arc_space_pause = 0;
  t->inst_skip = 0;
  t->inst_no_stream = 0;
  t->inst_skip_why[0] = 0;
  t->q_relink_n = 0;
  t->q_relink_ws = 0;
  t->q_relink_ts = 0;
  t->q_relink_bad = 0;
  t->q_relink_off = 0;
  t->q_relink_prev_bps = 0;
  t->q_peak_bps = 0;
  if(path_join(part, sizeof(part), t->dir, t->name, ".part") ||
     path_join(final, sizeof(final), t->dir, t->name, "")) {
    snprintf(t->err, sizeof(t->err), "目标路径过长");
    return -3;
  }
  /* 0.22.0「自动选择」或「先下后装」勾选时，压缩包走专用流程：下载前预检 pkg
   * 与空间 → 完整下载（可断点续传）→ 本地全量解压 → 删原包 → 安装最大 pkg；
   * 单卷存储模式包改走偏移映射直装或边下边装（见 dl_archive_after_attempt）。
   * 先打标，供 worker 在下载完成后做本地解压。0.17.8 起分卷压缩包也走此流程
   * （跳过 pkg 预检，改为检查同组分卷是否都在队列；解压统一交给
   * wfm-7zip-helper）。两者都不勾选时不自动安装，压缩包只下载不解压。 */
  if(auto_install_on()) {
    int split_member = arc_split_detect(t, NULL);

    if(split_member || rar_name_is_rar(t->name) || zip_name_is_zip(t->name)) {
      t->archive_after = 1;
      if(split_member) {
        t->arc_split = 1;
        t->arc_needs_helper = 1;
      }
    }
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
  /* 有 .part 进度就不再走省空间：那说明上次是普通下载（或旧版本），保留
   * 能续传的 .part 比省空间更重要。 */
  had_part = have > 0;
  t->notkept = 0;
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
    /* 0.22.0 安装方式任一勾选时，压缩包都先预检包内最大 pkg 与磁盘峰值：
     * 自动选择时单卷存储模式包可走偏移映射边下边装，先下后装（或包太小/
     * 无 Range）时完整下载后偏移映射直装；其它压缩包预检通过后走普通下载
     * 完整落盘，完成后由 worker 用 wfm-7zip-helper 解压、删原包并安装最大
     * pkg。两项都不勾选时不自动安装，不进入此流程。 */
    if(auto_install_on() && !t->cancel &&
       (t->arc_split || rar_name_is_rar(t->name) || zip_name_is_zip(t->name) ||
        arc_split_detect(t, NULL))) {
      int arc_rc = dl_archive_after_attempt(t, fd, have, total, prc == 0, hdrs,
                                            ua, part, final);

      if(arc_rc != 1) {
        return arc_rc;
      }
      /* 返回 1：改为普通下载，完成后由 worker 本地解压并安装。 */
    }
    /* 0.24.0 只自动安装基本游戏本体：大 pkg 开启边下边装前，先用 Range 读
     * pkg 头（条目表 + PARAM.SFO）判定类型与安装状态：
     *   - 补丁/更新包、DLC、应用、其它或基本游戏已安装 → 本次不发起流式安装，
     *     完成后也不调安装器，按普通文件下载并保留安装包；
     *   - 读不到/解析不了 → 记 inst_no_stream，本次不发起边下边装，下载完成后
     *     本地判定类型再决定（安装或跳过）。 */
    if(auto_install_on() && prc == 0 && total >= SEG_MIN_BYTES &&
       !t->inst_skip && inst_pkg_name(t->name)) {
      char why[160];
      int dec = dl_pkg_decide_remote(t, hdrs, ua, 0, total, why, sizeof(why));

      if(dec == DL_PKG_DECIDE_SKIP) {
        t->inst_skip = 1;
        snprintf(t->inst_skip_why, sizeof(t->inst_skip_why), "%.40s", why);
        boot_trace("下载完成后自动安装 %s：%s，跳过边下边装与下载后安装"
                   "（只自动安装游戏本体；按普通文件下载，安装包保留）",
                   t->name, why);
      } else if(dec == DL_PKG_DECIDE_DEFER) {
        t->inst_no_stream = 1;
        boot_trace("下载完成后自动安装 %s：%s，本次不发起边下边装/省空间，"
                   "下载完成后本地判定类型与安装状态",
                   t->name, why[0] ? why : "预读 pkg 头失败");
      } else {
        boot_trace("下载完成后自动安装 %s：%s，继续边下边装",
                   t->name, why[0] ? why : "游戏本体未安装");
      }
    }
    /* All three sources use the segmented engine; each has its own configurable
     * per-file connection count (q_conns / link_conns / bd_conns, default 8,
     * range 1–16) — see task_conns().
     * Baidu's CDN plays by Range as the probe just proved and the ranges share
     * one signed link; when the CDN refuses a range with 403/412 the attempt
     * mints a fresh link and resumes from the saved map, and when the whole
     * pool is refused outright the contiguous prefix is kept and the
     * single-connection path below finishes the file.
     * A file under SEG_MIN_BYTES still goes straight to single connection. */
    if(total >= SEG_MIN_BYTES && prc == 0) {
      int conns = task_conns(t);
      int bd_refreshes = 0;
      int seg;
      int use_trim = 0;
      char trim_dir[1024];

      trim_dir[0] = 0;
      /* 0.22.0 省空间：只在自动选择（边下边装）且安装包足够大时启用。
       * 先下后装不在这里边下边装。预检已证明服务器支持 Range 且文件够大，
       * 这里先建空的分块目录。 */
      if(!had_part && !t->inst_skip && !t->inst_no_stream &&
         dl_stream_trim_enabled() && dl_stream_enabled() && !g_inst_after &&
         inst_pkg_name(t->name)) {
        char iodir[300];

        snprintf(trim_dir, sizeof(trim_dir), "%s/.pandl-trim-%d",
                 storage_io(t->dir, iodir, sizeof(iodir)), t->id);
        use_trim = 1;
      }
      if(use_trim) {
        int mrc;

        /* 省空间没有 .part：把刚建出来的空 .part/位图清掉，免得完成路径看到
         * 一个 0 字节文件。 */
        close(fd);
        fd = -1;
        unlink(part);
        {
          char mpath[1024];

          map_path(mpath, sizeof(mpath), t);
          if(mpath[0]) {
            unlink(mpath);
          }
        }
        t->done = 0;
        boot_trace("边下边装（省空间） %s：开始，%lld 字节，分块 %lld MiB，"
                   "不保留安装包",
                   t->name, total, (2 * SEG_BYTES) >> 20);
        mrc = dl_run_trim(t, total, conns, trim_dir);
        if(mrc == 0) {
          if(t->total <= 0) {
            t->total = t->done;
          }
          t->err[0] = 0;
          return 0;
        }
        if(t->pause && (mrc == -2 || mrc == -5 || mrc == -1 || mrc == -4 ||
                        mrc == SEG_RELINK)) {
          /* 可恢复暂停：不 abort 会话、不删分块目录，直接落 PAUSED。 */
          t->notkept = 0;
          return -2;
        }
        if(mrc == -6 || mrc == -5 ||
           (mrc != -2 && inst_stream_blocked(t->id))) {
          /* 安装器没起来、被拒或中途中止：退回普通下载，从头开始。 */
          inst_trim_drop(trim_dir);
          dl_trim_release(t->id);
          if(t->cancel) {
            return -2;
          }
          boot_trace("边下边装（省空间） %s：退回普通下载（重新开始）", t->name);
          fd = open(part, O_RDWR | O_CREAT, 0777);
          if(fd < 0) {
            snprintf(t->err, sizeof(t->err), "无法写入 %s: %s", part,
                     strerror(errno));
            return -3;
          }
          (void)fchmod(fd, 0777);
          have = 0;
          t->done = 0;
          t->notkept = 0;
          use_trim = 0;
        } else {
          inst_stream_abort(t->id, mrc == -2 ? "下载已暂停或取消" : "下载中断");
          inst_trim_drop(trim_dir);
          return mrc;
        }
      }

      for(;;) {
        seg = dl_segmented(t, fd, have, total, conns, 0, NULL, NULL, 0, 0);
        if(seg == SEG_RELINK && !t->cancel && t->fid[0] &&
           task_src(t) != DL_SRC_BAIDU) {
          char fresh[QUARK_URL_MAX];
          char qerr[300];

          /* 0.29.0 夸克低速自动换链：分片位图已由 dl_segmented 退出时落盘，
           * 换一条新直链（连同轮换后的 cookie 与请求头快照）后重入续下；
           * 边下边装会话不动，重入时 inst_stream_live 仍为真会直接沿用。 */
          if(quark_direct_fresh(t->fid, fresh, sizeof(fresh), qerr,
                                sizeof(qerr)) == 0) {
            snprintf(t->url, sizeof(t->url), "%s", fresh);
            dl_set_cookie(quark_download_cookie());
            hdr_snapshot_for(t, hdrs, sizeof(hdrs));
            have = total;
            t->err[0] = 0;
            boot_trace("夸克 %s：已换新直链，继续下载（本次第 %d 次自动换链，"
                       "已完成 %lld/%lld 字节）",
                       t->name, t->q_relink_n, t->done, total);
            continue;
          }
          boot_trace("夸克 %s：自动换链取直链失败（%.100s），沿用旧直链继续",
                     t->name, qerr);
          sleep(2);
          continue;
        }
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

          inst_stream_abort(t->id, "落盘失败");
          close(fd);
          snprintf(t->err, sizeof(t->err), "落盘失败: %s", strerror(saved));
          return -1;
        }
        /* 数据齐了：唤醒还在等的回环读请求。随后 .part 改名不影响回环源，
         * 它持有自己的 fd，仍指向同一个 inode。 */
        inst_stream_done(t->id);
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
         * from there - the file still finishes, just slower. 流式安装读到的是
         * 旧的预分配 .part，继续等只会卡住，先中止；下完后由完成路径整包装。 */
        char mpath[1024];
        long long prefix;

        inst_stream_abort(t->id, "下载降回单连接，边下边装中断");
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
        boot_trace("百度 %s：分片连接仍被拒，降回单连接，从 %lld 字节续传",
                   t->name, prefix);
      } else {
        /* A segmented failure: -2/-3 fall through to the worker's state
         * machine; -1 means "retry the whole file". */
        inst_stream_abort(t->id, "下载中断");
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
  /* 省空间会话的临时分块目录。已经完成（DL_INSTALLED）的任务不在这里删：
   * PS5 可能还在读最后几块，由回环源读完/退出时自己清理，删了反而会让它
   * 只能走网盘现取。 */
  if(t->state != DL_INSTALLED) {
    char td[1024];
    char iodir[300];

    if(snprintf(td, sizeof(td), "%s/.pandl-trim-%d",
                storage_io(t->dir, iodir, sizeof(iodir)), t->id) > 0) {
      inst_trim_drop(td);
      dl_trim_release(t->id);
    }
  }
  prune_empty_parents(t);
}

/* "下载后再装"（非边下边装）以及压缩包安装完成后的安装监视：
 * inst_start_file / inst_stream_begin_at 返回 0 只表示 PS5 接受了安装任务，
 * 安装数据还在通过回环源被拉取。另起一个轻量线程等 PS5 把数据拉完（连接全关
 * 且静默）：省空间开启时删掉对应原文件并把任务标成"已安装"，省空间未开启则
 * 保留。被拒、中止、超时或已被别的安装顶替一律保留。
 * kind：0 = 普通 .pkg；1 = 压缩包解压出的最大 pkg；2 = 单卷存储模式压缩包
 * （偏移映射，安装数据拉完后删除原压缩包）。删不删只由「省空间」开关决定。 */
struct post_watch_arg {
  int task_id;
  int kind;
  char full[1024];
  char name[512];
  long long size;
};

static const char *
post_watch_label(int kind) {
  return kind == 2 ? "下载完成后安装（单卷存储压缩包）：原压缩包安装完成" :
         kind == 1 ? "下载完成后安装（压缩包）：最大 pkg 安装完成" :
                     "省空间：安装完成";
}

static const char *
post_watch_what(int kind) {
  return kind == 2 ? "原压缩包" :
         kind == 1 ? "最大 pkg" : "安装包";
}

static int
trim_remove_downloaded_pkg(int task_id, const char *name, const char *full,
                           long long size) {
  char iobuf[1024];
  const char *io = storage_io(full, iobuf, sizeof(iobuf));
  struct stat st;
  int i;
  int ok = 0;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < g_count; i++) {
    if(g_task[i].id == task_id) {
      break;
    }
  }
  if(i < g_count && (g_task[i].state == DL_DONE ||
                     g_task[i].state == DL_INSTALLED) &&
     !strcmp(g_task[i].name, name) && stat(io, &st) == 0 &&
     S_ISREG(st.st_mode) && st.st_size == size) {
    if(unlink(io) == 0 || errno == ENOENT) {
      struct stat chk;

      if(stat(io, &chk) != 0 && errno == ENOENT) {
        g_task[i].state = DL_INSTALLED;
        g_task[i].notkept = 1;
        g_task[i].err[0] = 0;
        save_locked();
        ok = 1;
      }
    }
  }
  pthread_mutex_unlock(&g_lock);
  return ok;
}

static void *
post_inst_watch_thread(void *arg) {
  struct post_watch_arg *w = (struct post_watch_arg *)arg;
  int i;
  int del_tries = 0;
  char diag[360];

  inst_local_pull_diag(w->task_id, diag, sizeof(diag));
  boot_trace("%s：开始监视安装拉取 %s，目标文件 %s：%s",
             w->kind == 2 ? "下载完成后安装（单卷存储压缩包）" :
             (w->kind == 1 ? "下载完成后安装（压缩包）" : "下载完成后再装"),
             w->name, w->full, diag);

  for(i = 0; i < 2400; i++) { /* 最多等 2 小时，每 3 秒查一次 */
    int st = inst_local_pull_done(w->task_id);

    if(st < 0) {
      inst_local_pull_diag(w->task_id, diag, sizeof(diag));
      boot_trace("%s: %s 安装被拒/中止或已被顶替，保留%s（%s）",
                 post_watch_label(w->kind), w->name,
                 post_watch_what(w->kind), diag);
      free(w);
      return NULL;
    }
    if(st > 0) {
      /* 删文件只受「省空间」开关控制：未勾选时保留原文件。 */
      if(dl_stream_trim_enabled()) {
        if(trim_remove_downloaded_pkg(w->task_id, w->name, w->full, w->size)) {
          boot_trace("%s：已删除%s %s（%lld 字节，已复查磁盘不存在）",
                     post_watch_label(w->kind), post_watch_what(w->kind),
                     w->full, w->size);
          free(w);
          return NULL;
        }
        /* 任务状态可能还没由 worker 落定（边下边装/偏移映射在下载完成的
         * 同一时刻就启动本监视），稍等重试；确实删不掉再打日志退出。 */
        if(del_tries < 10) {
          del_tries++;
          sleep(3);
          continue;
        }
        boot_trace("%s：%s 已确认供数完成，但删除 %s 未生效（文件被移动/"
                   "重下或仍在被写入）",
                   post_watch_label(w->kind), w->name, w->full);
      } else if(w->kind == 2) {
        boot_trace("下载完成后安装（单卷存储压缩包）: %s 安装完成，未开启省空间，"
                   "原压缩包保留",
                   w->name);
      } else if(w->kind == 1) {
        boot_trace("下载完成后安装（压缩包）: %s 安装完成，未开启省空间，最大 pkg 保留",
                   w->name);
      } else {
        boot_trace("下载完成后再装: %s 已完成安装数据拉取，安装包保留", w->name);
      }
      free(w);
      return NULL;
    }
    if(i > 0 && i % 7 == 0) { /* 约每 21 秒打一次等待原因 */
      inst_local_pull_diag(w->task_id, diag, sizeof(diag));
      boot_trace("安装后监视：仍在等安装拉取完成%s %s：%s",
                 dl_stream_trim_enabled() ? "，暂不删原文件" : "，原文件保留",
                 w->name, diag);
    }
    sleep(3);
  }
  boot_trace("%s: %s 等待安装拉取超时（2 小时），保留%s", post_watch_label(w->kind),
             w->name, post_watch_what(w->kind));
  free(w);
  return NULL;
}

static void
post_inst_watch_start(int task_id, const char *full, const char *name,
                      int kind) {
  struct post_watch_arg *w;
  struct stat st;
  pthread_t th;
  pthread_attr_t attr;

  w = (struct post_watch_arg *)calloc(1, sizeof(*w));
  if(!w) {
    return;
  }
  w->task_id = task_id;
  w->kind = kind == 2 ? 2 : (kind ? 1 : 0);
  snprintf(w->full, sizeof(w->full), "%s", full ? full : "");
  snprintf(w->name, sizeof(w->name), "%s", name ? name : "");
  {
    /* M.2 任务路径是 /mnt/ext1 视图，真实读写要走 /mnt/original_m2 映射。 */
    char iobuf[1024];
    const char *io = storage_io(w->full, iobuf, sizeof(iobuf));

    if(io && stat(io, &st) == 0) {
      w->size = (long long)st.st_size;
    }
  }
  if(pthread_attr_init(&attr) == 0) {
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if(pthread_create(&th, &attr, post_inst_watch_thread, w) == 0) {
      pthread_attr_destroy(&attr);
      return;
    }
    pthread_attr_destroy(&attr);
  }
  free(w);
}

/* 0.22.0：单卷存储模式压缩包「先完整下载再安装」路径（先下后装模式，或自动
 * 选择下包太小/服务端无 Range）。下载完成后直接以 pkg 在压缩包内的偏移发起
 * 安装（不调用 helper 解压、不落盘解压产物）；原压缩包在安装期间保留给安装
 * 器读取，省空间开启时由安装后监视在数据拉完后删除。直装没发起（记录不可用/
 * 安装器忙等）时恢复 archive_after 并保留压缩包，由 worker 走 wfm-7zip-helper
 * 解压安装兜底，下载已完成的状态不变。 */
static int
dl_store_direct_install(dl_task *t) {
  char final[1024];
  char iobuf[1024];
  const char *io;
  char pkg_name[256];
  const char *base;
  struct stat st;
  char serr[220];
  int trim = dl_stream_trim_enabled();

  t->arc_store_direct = 0;
  t->archive_after = 0;
  t->arc_needs_helper = 0;
  if(!t->arc_pkg_rel[0] || t->arc_pkg_size <= 0 || t->arc_data_off < 0 ||
     path_join(final, sizeof(final), t->dir, t->name, "") != 0) {
    t->archive_after = 1;
    boot_trace("下载完成后安装（压缩包·存储）%s：完整下载后无法偏移映射安装"
               "（记录或压缩包不可用），转 wfm-7zip-helper 解压后安装",
               t->name);
    return -1;
  }
  io = storage_io(final, iobuf, sizeof(iobuf));
  if(!io || stat(io, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
    t->archive_after = 1;
    boot_trace("下载完成后安装（压缩包·存储）%s：完整下载后无法偏移映射安装"
               "（记录或压缩包不可用），转 wfm-7zip-helper 解压后安装",
               t->name);
    return -1;
  }
  /* 0.24.0 只自动安装基本游戏本体：完整下载后本地读内嵌 pkg（偏移
   * t->arc_data_off，长度 t->arc_pkg_size）判定类型与安装状态；补丁/更新包、
   * DLC、应用、其它、无法识别或基本游戏已安装 → 不解压、不发安装器、原压缩包保留。 */
  {
    char why[160];

    if(dl_pkg_skip_local(io, t->arc_data_off, t->arc_pkg_size, why,
                         sizeof(why))) {
      t->inst_skip = 1;
      snprintf(t->inst_skip_why, sizeof(t->inst_skip_why), "%.40s", why);
      t->arc_pkg_rel[0] = 0;
      t->arc_pkg_size = 0;
      boot_trace("下载完成后安装（压缩包·存储）%s：%s，跳过自动安装"
                 "（只自动安装游戏本体；不解压，原压缩包保留）",
                 t->name, why);
      return 0;
    }
  }
  base = strrchr(t->arc_pkg_rel, '/');
  base = base ? base + 1 : t->arc_pkg_rel;
  snprintf(pkg_name, sizeof(pkg_name), "%s", base);
  serr[0] = 0;
  if(inst_stream_begin_at(t->id, final, pkg_name, t->arc_pkg_size,
                          (long long)st.st_size, t->arc_data_off, NULL, NULL,
                          0, serr, sizeof(serr)) != 0) {
    /* 直装没发起（安装器忙/参数不符等）：压缩包完整可用，恢复 archive_after
     * 让 worker 走 wfm-7zip-helper 解压安装最大 pkg 兜底，不重下压缩包。 */
    t->archive_after = 1;
    boot_trace("下载完成后安装（压缩包·存储）%s：完整下载后发起内嵌 %s 安装"
               "失败：%s，转 wfm-7zip-helper 解压后安装",
               t->name, pkg_name, serr[0] ? serr : "不可用");
    return -1;
  }
  inst_stream_mark(t->id, 0, t->arc_pkg_size);
  inst_stream_done(t->id);
  boot_trace("下载完成后安装（压缩包·存储）%s：已完整下载，直接以包内 %s 偏移 "
             "%lld 发起安装（不解压，%s）",
             t->name, pkg_name, t->arc_data_off,
             trim ? "安装数据拉完后删除原压缩包" : "保留原压缩包");
  if(trim) {
    post_inst_watch_start(t->id, final, t->name, 2);
  }
  return 0;
}

static int
arc_extract_cancel(void *ctx) {
  dl_task *t = (dl_task *)ctx;

  return (t->cancel || t->pause) ? 1 : 0;
}

/* ---------------- 0.25.0 分卷压缩包边下边解（B2 流式 helper） ----------------
 *
 * 满足条件的组（RAR 分卷 / 数字分卷 .7z.001、.zip.001 / WinZip 分卷 ZIP
 * .z01…+.zip，且开启了自动安装）：
 *   - 下载按卷顺序进行：RAR 1..N；7z/.zip.001 先末卷再 1..N-1；WinZip 分卷
 *     ZIP 先末卷 .zip 再 .z01..N（helper 打开要先读末尾目录/中央目录），由
 *     pump_locked 里的 arc_split_stream_gate_locked 保证同组按卷序起跑，
 *     同时最多下「该来源并发数」卷（0.30.0；0.30.1 起整批入队后统一调度）；
 *   - 入口卷与首卷就绪后立即起后台线程调用 helper EXTRACT_STREAM，
 *     helper 缺下一卷时阻塞等待它出现，下载与解压重叠；
 *   - 全部卷下载完成后由原来的收尾选举任务 dl_archive_after_finish_inner 接管
 *     流式结果：成功直接走 archive_finish_commit；helper 不支持/通信失败时
 *     回退普通整包解压；密码/覆盖/空间/解压错误沿用原分支；
 *   - 下载暂停时不取消 helper 的流式任务：解压进度保持等待，恢复下载后继续；
 *     只有用户取消任一卷（单个取消/全部取消）或 Pan-DL 进程消失（helper 检测到
 *     连接断开）时才中止解压；下载永久失败/解压出错沿用原分支。
 * 组级任务最多 SPLIT_STREAM_MAX 个，状态都在 g_lock 下读写。 */

#define SPLIT_STREAM_MAX 4
#define SPLIT_STREAM_IDLE 0
#define SPLIT_STREAM_RUNNING 1
#define SPLIT_STREAM_OK 2
#define SPLIT_STREAM_FAIL 3
#define SPLIT_STREAM_ABORT 4
/* 0.28.0：helper 等缺卷的等待上限传 0xFFFFFFFF（helper 视为不超时）：暂停下载时
 * 一直等，直到用户取消（CANCEL）或 helper 发现与 Pan-DL 的连接断开。 */
#define SPLIT_STREAM_WAIT_FOREVER 0xFFFFFFFFu
/* split_stream_adopt 的返回值：没有可接管的流式任务，走普通 helper 解压。 */
#define SPLIT_STREAM_NONE 1001

typedef struct {
  int used;
  int state;
  int anchor_id; /* 0.25.2：首卷任务 id；0.30.4 起存“当前显示解压进度”的分卷任务
                  * id，随下载前沿从首卷切到最新就绪的卷 */
  int adopted;   /* 0.25.2：收尾任务已接管进度显示，不再写回镜像任务 */
  char dir[300];
  char key[512];
  unsigned long long job_id;
  int cancel;
  long long ex_done;
  long long ex_total;
  int hrc;
  char hcode[64];
  char hmsg[200];
} split_stream_job;

typedef struct {
  int job_index;
  unsigned long long job_id;
  char first_path[1024];
  char out_dir[1024];
  char pwd[257];
  int overwrite;
  unsigned int wait_ms;
  int vol_count;
  unsigned long long *vol_sizes;
  char name[512];
} split_stream_arg;

static split_stream_job g_split_stream[SPLIT_STREAM_MAX];
static unsigned long long g_split_stream_seq;

static int
split_ci_ends(const char *s, const char *lit) {
  size_t n = strlen(s);
  size_t m = strlen(lit);
  size_t i;

  if(n < m || m == 0) {
    return 0;
  }
  for(i = 0; i < m; i++) {
    unsigned char a = (unsigned char)s[n - m + i];
    unsigned char b = (unsigned char)lit[i];

    if(a >= 'A' && a <= 'Z') {
      a = (unsigned char)(a + ('a' - 'A'));
    }
    if(b >= 'A' && b <= 'Z') {
      b = (unsigned char)(b + ('a' - 'A'));
    }
    if(a != b) {
      return 0;
    }
  }
  return 1;
}

/* 流式解压格式：RAR 分卷（.partNN.rar / .rar+.rNN）0；数字分卷（.7z.001、
 * .zip.001…）1；WinZip 分卷 ZIP（.z01…+.zip）2；其它 -1（不参与流式，走
 * 整组下载完后的普通 helper 解压）。 */
static int
split_stream_fmt(const arc_split_info *me) {
  if(!me) {
    return -1;
  }
  if(me->kind == ARC_SPLIT_PART || me->kind == ARC_SPLIT_OLD) {
    return 0;
  }
  if(me->kind == ARC_SPLIT_ZIP) {
    return 2;
  }
  if(me->kind == ARC_SPLIT_NUM &&
     (split_ci_ends(me->key, ".7z") || split_ci_ends(me->key, ".zip"))) {
    return 1;
  }
  return -1;
}

/* 需持有 g_lock。 */
static dl_task *
split_member_locked(const char *dir, const arc_split_info *me, int number) {
  int i;

  for(i = 0; i < g_count; i++) {
    dl_task *e = &g_task[i];
    arc_split_info it;

    if(!e->id || strcmp(e->dir, dir) != 0) {
      continue;
    }
    if(!arc_split_same_group(me, e->name, &it)) {
      continue;
    }
    if(it.number == number) {
      return e;
    }
  }
  return NULL;
}

/* 需持有 g_lock。 */
static split_stream_job *
split_stream_find_locked(const char *dir, const char *key) {
  int i;

  for(i = 0; i < SPLIT_STREAM_MAX; i++) {
    split_stream_job *j = &g_split_stream[i];

    if(j->used && !strcmp(j->dir, dir) && !strcmp(j->key, key)) {
      return j;
    }
  }
  return NULL;
}

/* 需持有 g_lock：把后台流式解压的进度写到当前镜像任务（j->anchor_id）的解压
 * 字段。0.25.2：之前进度只留在 split_stream_job 里，要等全部卷下载完、收尾
 * 任务接管（split_stream_adopt）才复制给任务，页面在边下边解期间没有任何
 * “解压中”显示；现在首卷一就绪开跑就镜像过去，接管时再挪到收尾任务。
 * 0.30.4：镜像目标随下载前沿切换（见 split_stream_frontier_locked），
 * 页面提示跟着当前正在解压的那一卷走，不再一直停在首卷。 */
static void
split_stream_show_progress_locked(const split_stream_job *j, int on,
                                  long long done, long long total) {
  int i;

  if(!j || !j->anchor_id) {
    return;
  }
  for(i = 0; i < g_count; i++) {
    dl_task *e = &g_task[i];

    if(e->id != j->anchor_id) {
      continue;
    }
    if(on) {
      e->arc_extracting = 1;
      e->arc_ex_done = done;
      e->arc_ex_total = total;
    } else if(e->arc_extracting) {
      e->arc_extracting = 0;
      e->arc_ex_done = 0;
      e->arc_ex_total = 0;
    }
    return;
  }
}

/* 0.30.4：需持有 g_lock。按逻辑卷序找“已连续下载完成到的最新一卷”：
 * 流式解压按卷序读取，最多只能读到这里，页面解压提示跟着它切换。
 * （格式顺序：RAR 1..N；.7z.001/.zip.001 先末卷再 1..N，但缺口仍按 1 起算；
 *  WinZip 分卷入口 .zip 编号 0 由闸门先下，卷序 1..N 为 .z01…。） */
static dl_task *
split_stream_frontier_locked(const char *dir, const arc_split_info *me) {
  int start = (me->kind == ARC_SPLIT_OLD) ? 0 : 1;
  dl_task *last = NULL;
  int i;

  for(i = start; i < 4096; i++) {
    dl_task *e = split_member_locked(dir, me, i);

    if(!e) {
      break;
    }
    if(!(e->arc_split_ready || e->state == DL_DONE ||
         e->state == DL_INSTALLED)) {
      break;
    }
    last = e;
  }
  return last;
}

/* 需持有 g_lock：成员卷被取消/失败时让 helper 中止流式解压。0.28.0 起下载暂停
 * 不再调用这里：暂停只是让下载停下，helper 继续等缺卷，解压进度保持显示。 */
static void
split_stream_cancel_task_locked(const dl_task *t) {
  arc_split_info me;
  split_stream_job *j;

  if(!t || !t->arc_split || !t->name[0] ||
     !arc_split_parse_name(t->name, &me)) {
    return;
  }
  j = split_stream_find_locked(t->dir, me.key);
  if(j && j->state == SPLIT_STREAM_RUNNING) {
    j->cancel = 1;
  }
}

/* 需持有 g_lock：pump_locked 的分卷顺序下载闸门。返回 1 表示跳过该任务。
 * 0.25.1：前序卷只要还没下完（排队 / 下载中 / 暂停等待密码或用户暂停）就
 * 挡住后面的卷。0.30.0 起同组不再强制同时只下一卷：允许按「该来源并发数」
 * 同时下载多卷，但起跑顺序仍强制——顺序在前的卷必须已经在下载中（RUNNING），
 * 且这些在飞的前序卷数量未到并发上限，才放行本卷；前序卷排队中或暂停中
 * （等密码 / 空间 / 用户暂停）照旧挡住，后卷不能抢跑。已完成 / 失败 / 取消 /
 * 缺失的卷不挡也不占名额。流式解压仍由 helper 按需等卷，先下完的后续卷只是
 * 提前就绪，不改变解压顺序。 */
static int
arc_split_stream_gate_locked(const dl_task *t) {
  arc_split_info me;
  int fmt;
  int i;
  int maxnum = -1;
  int start;
  int norder = 0;
  int order[DL_MAX];
  int ahead = 0;
  int slot;
  int limit;

  if(!t || !t->id || !t->name[0] || !auto_install_on()) {
    return 0;
  }
  if(!arc_split_parse_name(t->name, &me)) {
    return 0;
  }
  fmt = split_stream_fmt(&me);
  if(fmt < 0 || !arc_split_active_locked(&me, t)) {
    return 0;
  }
  for(i = 0; i < g_count; i++) {
    const dl_task *e = &g_task[i];
    arc_split_info it;

    if(!e->id || strcmp(e->dir, t->dir) != 0) {
      continue;
    }
    if(!arc_split_same_group(&me, e->name, &it)) {
      continue;
    }
    if(it.number > maxnum) {
      maxnum = it.number;
    }
  }
  if(maxnum < 0) {
    return 0;
  }
  start = (me.kind == ARC_SPLIT_OLD) ? 0 : 1;
  if(fmt == 1 || fmt == 2) {
    /* 先下末卷（helper 打开时要读末尾目录/中央目录），再 1..N：
     *   数字分卷（7z/zip.001）：末卷是最大编号 maxnum（.00N）；
     *   WinZip 分卷 ZIP：末卷是 .zip，编号记 0，之后 .z01（1）…。 */
    int lastvol = (fmt == 2) ? 0 : maxnum;

    order[norder++] = lastvol;
    for(i = start; i <= maxnum && norder < DL_MAX; i++) {
      if(i != lastvol) {
        order[norder++] = i;
      }
    }
  } else {
    for(i = start; i <= maxnum && norder < DL_MAX; i++) {
      order[norder++] = i;
    }
  }
  slot = task_src(t) - 1;
  limit = (slot >= 0 && slot < DL_SRC_SLOTS) ? g_limit[slot] : 1;
  if(limit < 1) {
    limit = 1;
  }
  for(i = 0; i < norder; i++) {
    dl_task *e = split_member_locked(t->dir, &me, order[i]);

    if(!e) {
      continue;
    }
    if(e == t) {
      /* 本卷之前的前序卷都已在下载且未满并发上限（上面的循环保证）。 */
      return ahead >= limit ? 1 : 0;
    }
    /* 0.25.1：已完成 / 失败 / 取消 / 缺失的卷不挡，避免死锁；不占在飞名额。 */
    if(e->state == DL_DONE || e->state == DL_INSTALLED ||
       e->state == DL_FAILED || e->state == DL_CANCELED ||
       e->state == DL_MISSING) {
      continue;
    }
    /* 0.25.1：前序卷还在排队或暂停（等密码、空间、用户暂停）就挡住本卷。
     * 0.30.0：只有已在下载（RUNNING）的前序卷才允许与后卷并行，且计入在飞
     * 数，到并发上限即挡住。 */
    if(e->state != DL_RUNNING) {
      return 1;
    }
    ahead++;
    if(ahead >= limit) {
      return 1;
    }
  }
  return 0;
}

static int
split_stream_cancel_cb(void *ctx) {
  split_stream_arg *a = (split_stream_arg *)ctx;
  split_stream_job *j;
  int c = 0;

  pthread_mutex_lock(&g_lock);
  j = &g_split_stream[a->job_index];
  if(j->used && j->job_id == a->job_id) {
    c = j->cancel;
  }
  pthread_mutex_unlock(&g_lock);
  return c;
}

static void
split_stream_progress_cb(void *ctx, unsigned long long done,
                         unsigned long long total) {
  split_stream_arg *a = (split_stream_arg *)ctx;
  split_stream_job *j;

  pthread_mutex_lock(&g_lock);
  j = &g_split_stream[a->job_index];
  if(j->used && j->job_id == a->job_id) {
    j->ex_done = (long long)done;
    j->ex_total = (long long)total;
    if(!j->adopted) {
      split_stream_show_progress_locked(j, 1, j->ex_done, j->ex_total);
    }
  }
  pthread_mutex_unlock(&g_lock);
}

static void
split_stream_finish(split_stream_arg *a, int hrc, const char *code,
                    const char *msg) {
  split_stream_job *j;

  pthread_mutex_lock(&g_lock);
  j = &g_split_stream[a->job_index];
  if(j->used && j->job_id == a->job_id) {
    split_stream_show_progress_locked(j, 0, 0, 0);
    j->hrc = hrc;
    snprintf(j->hcode, sizeof(j->hcode), "%s", code ? code : "");
    snprintf(j->hmsg, sizeof(j->hmsg), "%s", msg ? msg : "");
    j->state = hrc == WFM_HLP_OK ? SPLIT_STREAM_OK :
               hrc == WFM_HLP_CANCELED ? SPLIT_STREAM_ABORT :
                                         SPLIT_STREAM_FAIL;
  }
  pthread_mutex_unlock(&g_lock);
}

static void *
split_stream_thread(void *arg) {
  split_stream_arg *a = (split_stream_arg *)arg;
  wfm_extract_cb cb;
  char code[64];
  char msg[200];
  char herr[220];
  int hrc;
  int caps;

  memset(&cb, 0, sizeof(cb));
  cb.cancel = split_stream_cancel_cb;
  cb.progress = split_stream_progress_cb;
  cb.ctx = a;
  code[0] = 0;
  msg[0] = 0;
  herr[0] = 0;
  if(wfm_helper_ensure(herr, sizeof(herr)) != 0) {
    split_stream_finish(a, WFM_HLP_IO, "helper_unavailable",
                        herr[0] ? herr : "wfm-7zip-helper 不可用");
    goto done;
  }
  caps = wfm_helper_caps();
  if(caps < 0 || !((unsigned int)caps & WFM_HLP_CAP_STREAM_VOLUME_WAIT)) {
    split_stream_finish(a, WFM_HLP_ERROR, "stream_unsupported",
                        "helper 不支持流式等卷");
    goto done;
  }
  boot_trace("分卷边下边解 %s：入口卷已就绪，启动流式解压（等后续卷下载完成）",
             a->name);
  hrc = wfm_helper_extract_stream(a->first_path, a->out_dir, a->job_id,
                                  a->pwd, a->overwrite, a->wait_ms,
                                  a->vol_sizes, a->vol_count, &cb, code,
                                  sizeof(code), msg, sizeof(msg));
  memset(a->pwd, 0, sizeof(a->pwd));
  if(hrc == WFM_HLP_OK) {
    boot_trace("分卷边下边解 %s：流式解压完成", a->name);
  } else {
    boot_trace("分卷边下边解 %s：流式解压结束 rc=%d code=%s msg=%.100s",
               a->name, hrc, code[0] ? code : "-", msg[0] ? msg : "");
  }
  split_stream_finish(a, hrc, code, msg);
done:
  free(a->vol_sizes);
  free(a);
  return NULL;
}

/* 需持有 g_lock：有卷下载完成时调用，满足条件就为该分卷组启动后台流式解压。 */
static void
split_stream_maybe_start_locked(dl_task *t) {
  arc_split_info me;
  int fmt;
  int i;
  int maxnum = -1;
  int start;
  int nvol = 0;
  dl_task *anchor;
  dl_task *entry;
  dl_task *last;
  dl_task *e;
  split_stream_job *job = NULL;
  split_stream_arg *arg;
  unsigned long long *sizes = NULL;
  char final[1024];
  char out_dir[1024];
  char *slash;
  pthread_attr_t attr;
  const pthread_attr_t *use = NULL;
  int attr_ok;
  pthread_t th;
  int started;
  const char *srcpwd = "";
  int srcow = 0;

  if(!t || !t->id || !t->arc_split || !auto_install_on()) {
    return;
  }
  if(!arc_split_parse_name(t->name, &me)) {
    return;
  }
  fmt = split_stream_fmt(&me);
  if(fmt < 0) {
    return;
  }
  /* 清掉没人接管的旧结果槽；本组已有流式任务在跑就直接返回。 */
  for(i = 0; i < SPLIT_STREAM_MAX; i++) {
    split_stream_job *j = &g_split_stream[i];

    if(!j->used) {
      continue;
    }
    if(j->state != SPLIT_STREAM_RUNNING) {
      split_stream_show_progress_locked(j, 0, 0, 0);
      j->used = 0;
      continue;
    }
    if(!strcmp(j->dir, t->dir) && !strcmp(j->key, me.key)) {
      /* 0.30.4：刚有一卷下完，把进度镜像切到最新的连续就绪分卷；已接管
       * （adopted）后显示归收尾任务，不再搬。 */
      if(!j->adopted) {
        dl_task *front = split_stream_frontier_locked(t->dir, &me);

        if(front && front->id != j->anchor_id) {
          split_stream_show_progress_locked(j, 0, 0, 0);
          j->anchor_id = front->id;
          if(j->ex_done > 0 || j->ex_total > 0) {
            split_stream_show_progress_locked(j, 1, j->ex_done, j->ex_total);
          }
        }
      }
      return;
    }
  }
  for(i = 0; i < g_count; i++) {
    arc_split_info it;

    e = &g_task[i];
    if(!e->id || strcmp(e->dir, t->dir) != 0) {
      continue;
    }
    if(!arc_split_same_group(&me, e->name, &it)) {
      continue;
    }
    if(it.number > maxnum) {
      maxnum = it.number;
    }
  }
  if(maxnum < 0) {
    return;
  }
  start = (me.kind == ARC_SPLIT_OLD) ? 0 : 1;
  anchor = split_member_locked(t->dir, &me, start);
  if(fmt == 2) {
    /* WinZip 分卷 ZIP：入口是末卷 .zip（中央目录在它这里），进度镜像到首卷
     * .z01；下载顺序由闸门保证 .zip → .z01 → .z02…。 */
    entry = split_member_locked(t->dir, &me, 0);
    last = NULL;
  } else {
    entry = anchor;
    last = split_member_locked(t->dir, &me, maxnum);
  }
  if(!anchor || !entry || (fmt == 1 && !last)) {
    return;
  }
  if(!(anchor->arc_split_ready || anchor->state == DL_DONE ||
       anchor->state == DL_INSTALLED)) {
    return;
  }
  /* 0.25.1：密码 / 覆盖确认可能是提交在收尾的末卷（t）上的，而首卷 anchor
   * 早已 DL_DONE 并清掉了 pwd/overwrite。只抄 anchor 会让流式 helper 拿着空
   * 密码开跑、失败后末卷又弹“请输入密码”，输对也永远循环。这里优先取刚就绪
   * 的 t，其次首卷，再扫同组其它成员。 */
  if(t->pwd[0]) {
    srcpwd = t->pwd;
  } else if(anchor->pwd[0]) {
    srcpwd = anchor->pwd;
  }
  if(t->overwrite || anchor->overwrite) {
    srcow = 1;
  }
  if(!srcpwd[0] || !srcow) {
    for(i = 0; i < g_count; i++) {
      e = &g_task[i];
      if(!e->id || strcmp(e->dir, t->dir) != 0) {
        continue;
      }
      if(!arc_split_same_group(&me, e->name, NULL)) {
        continue;
      }
      if(!srcpwd[0] && e->pwd[0]) {
        srcpwd = e->pwd;
      }
      if(e->overwrite) {
        srcow = 1;
      }
    }
  }
  if(fmt == 1) {
    /* 7z / .zip.001：打开时要读末尾目录/中央目录，末卷也得先就绪。 */
    if(!(last->arc_split_ready || last->state == DL_DONE ||
         last->state == DL_INSTALLED)) {
      return;
    }
    nvol = maxnum;
  } else if(fmt == 2) {
    /* WinZip 分卷 ZIP：入口末卷 .zip 先下完（中央目录在它这里），首卷 .z01
     * 就绪后即可打开边下边解。卷大小顺序：.z01..zNN，最后一个为末卷 .zip。 */
    if(!(entry->arc_split_ready || entry->state == DL_DONE ||
         entry->state == DL_INSTALLED)) {
      return;
    }
    nvol = maxnum + 1;
  }
  if(fmt == 1 || fmt == 2) {
    if(nvol <= 0 || nvol > 4096) {
      return;
    }
    sizes = (unsigned long long *)calloc((size_t)nvol, sizeof(*sizes));
    if(!sizes) {
      return;
    }
    for(i = 1; i <= maxnum; i++) {
      e = split_member_locked(t->dir, &me, i);
      if(!e) {
        free(sizes);
        return;
      }
      if(e->arc_vol_size > 0) {
        sizes[i - 1] = (unsigned long long)e->arc_vol_size;
      } else if(e->total > 0) {
        sizes[i - 1] = (unsigned long long)e->total;
      } else {
        free(sizes);
        return;
      }
    }
    if(fmt == 2) {
      if(entry->arc_vol_size > 0) {
        sizes[nvol - 1] = (unsigned long long)entry->arc_vol_size;
      } else if(entry->total > 0) {
        sizes[nvol - 1] = (unsigned long long)entry->total;
      } else {
        free(sizes);
        return;
      }
    }
  }
  if(path_join(final, sizeof(final), t->dir, entry->name, "") != 0) {
    free(sizes);
    return;
  }
  snprintf(out_dir, sizeof(out_dir), "%s", final);
  slash = strrchr(out_dir, '/');
  if(slash && slash != out_dir) {
    *slash = 0;
  }
  for(i = 0; i < SPLIT_STREAM_MAX; i++) {
    if(!g_split_stream[i].used) {
      job = &g_split_stream[i];
      break;
    }
  }
  if(!job) {
    free(sizes);
    return;
  }
  arg = (split_stream_arg *)calloc(1, sizeof(*arg));
  if(!arg) {
    free(sizes);
    return;
  }
  arg->job_index = (int)(job - g_split_stream);
  arg->job_id = ++g_split_stream_seq + 0x40000000ULL;
  snprintf(arg->first_path, sizeof(arg->first_path), "%s", final);
  snprintf(arg->out_dir, sizeof(arg->out_dir), "%s", out_dir);
  snprintf(arg->pwd, sizeof(arg->pwd), "%s", srcpwd);
  arg->overwrite = srcow;
  arg->wait_ms = SPLIT_STREAM_WAIT_FOREVER; /* 0.28.0：不超时，暂停下载也保持等待 */
  arg->vol_count = nvol;
  arg->vol_sizes = sizes;
  snprintf(arg->name, sizeof(arg->name), "%s", entry->name);

  job->used = 1;
  job->state = SPLIT_STREAM_RUNNING;
  job->anchor_id = anchor->id;
  job->adopted = 0;
  snprintf(job->dir, sizeof(job->dir), "%s", t->dir);
  snprintf(job->key, sizeof(job->key), "%s", me.key);
  job->job_id = arg->job_id;
  job->cancel = 0;
  job->ex_done = 0;
  job->ex_total = 0;
  job->hrc = 0;
  job->hcode[0] = 0;
  job->hmsg[0] = 0;

  attr_ok = (pthread_attr_init(&attr) == 0);
  if(attr_ok && pthread_attr_setstacksize(&attr, 512u * 1024u) == 0) {
    use = &attr;
  }
  started = pthread_create(&th, use, split_stream_thread, arg) == 0;
  if(attr_ok) {
    pthread_attr_destroy(&attr);
  }
  if(!started) {
    job->used = 0;
    job->state = SPLIT_STREAM_IDLE;
    free(arg->vol_sizes);
    free(arg);
    return;
  }
  pthread_detach(th);
  boot_trace("分卷边下边解 %s：后台启动流式解压（fmt=%d 卷数=%d）", entry->name,
             fmt,
             fmt == 2 ? maxnum + 1 : (fmt == 1 ? maxnum : maxnum - start + 1));
}

/* 收尾任务接管流式解压结果：等待后台线程结束并返回 WFM_HLP_*；没有/需要
 * 回退时返回 SPLIT_STREAM_NONE（调用方改走普通整包解压）。 */
static int
split_stream_adopt(dl_task *t, char *code, size_t code_cap, char *msg,
                   size_t msg_cap) {
  arc_split_info me;
  split_stream_job *j = NULL;
  int state = SPLIT_STREAM_IDLE;
  int hrc;
  int partial;
  int lost = 0;
  long long ed;
  long long et;
  char lcode[64];
  char lmsg[200];

  if(!t || !t->arc_split || !auto_install_on()) {
    return SPLIT_STREAM_NONE;
  }
  if(!arc_split_parse_name(t->name, &me)) {
    return SPLIT_STREAM_NONE;
  }
  pthread_mutex_lock(&g_lock);
  j = split_stream_find_locked(t->dir, me.key);
  if(!j) {
    pthread_mutex_unlock(&g_lock);
    return SPLIT_STREAM_NONE;
  }
  for(;;) {
    state = j->state;
    if(state != SPLIT_STREAM_RUNNING) {
      break;
    }
    /* 0.28.0：暂停（t->pause）不取消 helper 流式解压，只等下载恢复后继续；
     * 真正取消（t->cancel 且不是暂停的临时 abort 标记）才中止。 */
    if(t->cancel && !t->pause) {
      j->cancel = 1;
    }
    ed = j->ex_done;
    et = j->ex_total;
    t->arc_extracting = 1;
    t->arc_ex_done = ed;
    t->arc_ex_total = et;
    /* 0.25.2：进度从首卷挪到收尾任务显示，避免页面同时出现两条解压提示。 */
    j->adopted = 1;
    if(j->anchor_id && j->anchor_id != t->id) {
      split_stream_show_progress_locked(j, 0, 0, 0);
    }
    pthread_mutex_unlock(&g_lock);
    usleep(200000);
    pthread_mutex_lock(&g_lock);
    if(!j->used) {
      lost = 1;
      break;
    }
  }
  if(lost) {
    t->arc_extracting = 0;
    split_stream_show_progress_locked(j, 0, 0, 0);
    pthread_mutex_unlock(&g_lock);
    return SPLIT_STREAM_NONE;
  }
  hrc = j->hrc;
  partial = j->ex_done > 0;
  lcode[0] = 0;
  lmsg[0] = 0;
  if(state == SPLIT_STREAM_OK) {
    hrc = WFM_HLP_OK;
  } else if(state == SPLIT_STREAM_ABORT) {
    hrc = WFM_HLP_CANCELED;
    snprintf(lcode, sizeof(lcode), "canceled");
  } else {
    snprintf(lcode, sizeof(lcode), "%s", j->hcode);
    snprintf(lmsg, sizeof(lmsg), "%s", j->hmsg);
  }
  j->used = 0;
  j->state = SPLIT_STREAM_IDLE;
  t->arc_extracting = 0;
  split_stream_show_progress_locked(j, 0, 0, 0);
  pthread_mutex_unlock(&g_lock);

  if(state == SPLIT_STREAM_OK) {
    boot_trace("下载完成后安装（分卷）%s：接管已完成的流式解压结果", t->name);
    return WFM_HLP_OK;
  }
  if(state == SPLIT_STREAM_ABORT) {
    if(t->pause || t->cancel || t->standby_pause) {
      if(code && code_cap) {
        snprintf(code, code_cap, "%s", lcode);
      }
      return WFM_HLP_CANCELED;
    }
    if(partial) {
      t->overwrite = 1; /* 覆盖的是本次流式解压留下的半成品 */
    }
    return SPLIT_STREAM_NONE;
  }
  /* FAIL：helper 不可用/不支持流式/通信错误 → 回退普通整包解压；密码、覆盖、
   * 空间、解压错误原样交回调用方按原有分支处理。 */
  if(!strcmp(lcode, "stream_unsupported") ||
     !strcmp(lcode, "helper_unavailable") ||
     !strcmp(lcode, "helper_disconnected") ||
     (hrc == WFM_HLP_IO && !lcode[0])) {
    if(partial) {
      t->overwrite = 1;
    }
    return SPLIT_STREAM_NONE;
  }
  if(code && code_cap) {
    snprintf(code, code_cap, "%s", lcode);
  }
  if(msg && msg_cap) {
    snprintf(msg, msg_cap, "%s", lmsg);
  }
  return hrc;
}

/* 解压成功：只记录结果，不在这里删原压缩包/分卷（0.24.0）。删除由 worker 在把
 * DL_INSTALLED 写入 downloads.txt 之后调用 archive_remove_sources() 完成：
 * “删包后、存状态前”掉电曾导致重启后任务仍是排队态、原包已没，于是整包重下。 */
static int
archive_finish_commit(dl_task *t, const char *out_dir, const char *rel,
                      long long out_size, long long arc_size) {
  char full[1800];
  const char *base;
  int n = snprintf(full, sizeof(full), "%s/%s", out_dir, rel);

  if(n <= 0 || (size_t)n >= sizeof(t->fallback_pkg)) {
    snprintf(t->err, sizeof(t->err), "解压出的 pkg 路径过长，无法安装");
    return -3;
  }
  /* 0.24.0 只自动安装基本游戏本体：解压出的最大 pkg 本地判定类型与安装状态；
   * 非游戏本体（补丁/更新包、DLC、应用、其它）、无法识别或基本游戏已安装 →
   * 不自动安装，但压缩包已经成功解压：解压出的最大 pkg 及其它解压产物保留，
   * 原压缩包/分卷仍按正常收尾在任务状态落盘后删除（复用 worker 的
   * archive_remove_sources()，不在解压函数里直接删）。 */
  {
    char why[160];

    if(dl_pkg_skip_local(full, 0, 0, why, sizeof(why))) {
      t->inst_skip = 1;
      snprintf(t->inst_skip_why, sizeof(t->inst_skip_why), "%.40s", why);
      snprintf(t->fallback_pkg, sizeof(t->fallback_pkg), "%s", full);
      t->fallback_is_after = 1;
      t->notkept = 0;
      t->need_pwd = 0;
      t->need_overwrite = 0;
      t->overwrite = 0;
      t->archive_after = 0;
      t->arc_needs_helper = 0;
      t->arc_pkg_rel[0] = 0;
      t->arc_pkg_size = 0;
      wipe_secret(t->pwd, sizeof(t->pwd));
      if(t->total <= 0) {
        t->total = arc_size;
      }
      t->done = t->total;
      boot_trace("下载完成后安装（压缩包）%s：%s，解压出的最大 pkg %s 保留但"
                 "跳过自动安装（只自动安装游戏本体；保存状态后删除原压缩包/分卷）",
                 t->name, why, full);
      return 0;
    }
  }
  snprintf(t->fallback_pkg, sizeof(t->fallback_pkg), "%s", full);
  t->fallback_is_after = 1;
  t->notkept = 1;
  t->need_pwd = 0;
  t->need_overwrite = 0;
  t->overwrite = 0;
  t->arc_needs_helper = 0;
  wipe_secret(t->pwd, sizeof(t->pwd));
  if(t->total <= 0) {
    t->total = arc_size;
  }
  t->done = t->total;
  base = strrchr(rel, '/');
  base = base ? base + 1 : rel;
  if(t->arc_split) {
    snprintf(t->err, sizeof(t->err),
             "分卷压缩包全部文件已解压，正在自动安装最大 pkg %s", base);
    boot_trace("下载完成后安装（分卷）%s：全部文件解压完成 → 最大 pkg %s"
               "（%lld 字节），保存状态后删除分卷压缩包，其它文件保留",
               t->name, full, out_size);
  } else {
    snprintf(t->err, sizeof(t->err),
             "压缩包全部文件已解压，正在自动安装最大 pkg %s", base);
    boot_trace("下载完成后安装（压缩包）%s：全部文件解压完成 → 最大 pkg %s"
               "（%lld 字节），保存状态后删除原压缩包，其它文件保留",
               t->name, full, out_size);
  }
  return 0;
}

/* 0.24.0：解压成功后的原压缩包/分卷删除。调用时机必须是 worker 已把任务状态
 * （DL_INSTALLED）持久化到 downloads.txt 之后：此前删包随后掉电，重启后任务还是
 * 排队态且原包已没，会整包重下。持久化后再删，最坏情况只是崩在删除前、留下
 * 原压缩包/分卷（不会被重下）。分卷组只清同组已完成卷的临时字段、保留任务并
 * 再保存一次（0.30.3 起不从队列移除整组分卷）。 */
static void
archive_remove_sources(dl_task *t, int was_split) {
  if(!t || !t->fallback_pkg[0] || !t->fallback_is_after) {
    return;
  }
  if(was_split) {
    int deleted = arc_split_remove_archives(t);

    boot_trace("下载完成后安装（分卷）%s：全部文件已解压，删除 %d 个分卷压缩包"
               "（队列保留全部分卷任务）", t->name, deleted);
    prune_empty_parents(t);
    arc_split_keep_siblings(t);
    pthread_mutex_lock(&g_lock);
    save_locked();
    pthread_mutex_unlock(&g_lock);
    return;
  }
  {
    char final[1024];

    if(path_join(final, sizeof(final), t->dir, t->name, "") == 0) {
      if(unlink(final) == 0) {
        boot_trace("下载完成后安装（压缩包）%s：全部文件已解压，删除原压缩包 %s",
                   t->name, final);
      } else if(errno != ENOENT) {
        boot_trace("下载完成后安装（压缩包）%s：删除原压缩包失败：%s", t->name,
                   strerror(errno));
      }
    }
    prune_empty_parents(t);
  }
}

/* 0.17.5「下载完成后安装」压缩包收尾：普通下载完成、完整压缩包已落盘后，
 * 本地全量解压出全部文件、删除原压缩包并交给 worker 的安装分支安装最大 pkg。
 * 0.17.6 起优先调用 wfm-7zip-helper（缺失时自动经 127.0.0.1:9021 ELF loader
 * 启动 /data/wfm/wfm-7zip-helper.elf），helper 不可用或通信失败时回退内置解压；
 * 加密/内置不支持的包已在预检标记 arc_needs_helper，不静默回退。
 * 成功返回 0；需要密码/覆盖确认/无 pkg 返回 -2 且已置 t->pause=1（仅用户取消
 * 时 t->pause 保持 0，worker 落 DL_CANCELED）；其余失败返回 -3 并写好 t->err。 */
static int
dl_archive_after_finish_inner(dl_task *t) {
  char final[1024];
  char out_dir[1024];
  char out_name[256];
  char aerr[220];
  char herr[220];
  char hcode[64];
  char hmsg[200];
  long long out_size = 0;
  struct stat st;
  char *slash;
  int rc;
  int use_helper = 0;

  if(!t || !t->archive_after || t->fallback_pkg[0]) {
    return 0;
  }
  if(t->arc_split) {
    char serr[200];
    char first_name[512];
    int scnt = 0;

    if(arc_split_check(t, serr, sizeof(serr), first_name,
                       sizeof(first_name), &scnt) != 1) {
      snprintf(t->err, sizeof(t->err), "%.110s",
               serr[0] ? serr : "分卷不齐，无法解压");
      boot_trace("下载完成后安装（分卷）%s：分卷检查失败：%s", t->name,
                 t->err);
      return -3;
    }
    if(path_join(final, sizeof(final), t->dir, first_name, "") != 0) {
      snprintf(t->err, sizeof(t->err), "分卷路径过长，无法解压");
      return -3;
    }
    boot_trace("下载完成后安装（分卷）%s：%d 卷全部下载完成，从%s %s "
               "调用 wfm-7zip-helper 解压",
               t->name, scnt, zip_name_is_zip(first_name) ? "末卷" : "首卷",
               first_name);
  } else if(path_join(final, sizeof(final), t->dir, t->name, "") != 0) {
    snprintf(t->err, sizeof(t->err), "压缩包路径过长，无法解压");
    return -3;
  }
  if(stat(final, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
    snprintf(t->err, sizeof(t->err),
             t->arc_split ? "首个分卷文件不存在或为空，无法解压" :
                            "压缩包文件不存在或为空，无法解压");
    return -3;
  }
  snprintf(out_dir, sizeof(out_dir), "%s", final);
  slash = strrchr(out_dir, '/');
  if(slash && slash != out_dir) {
    *slash = 0;
  }
  out_name[0] = 0;
  aerr[0] = 0;
  herr[0] = 0;
  hcode[0] = 0;
  hmsg[0] = 0;
  if(!t->arc_split && !zip_name_is_zip(t->name) &&
     !rar_name_is_rar(t->name)) {
    return 0;
  }

  /* 0.17.6：优先 helper。它不存在时自动启动；已连上但无 PONG 不重启。
   * 0.17.8：分卷压缩包只能由 helper 解压（内置解压器不支持跨卷）。 */
  if(t->arc_split) {
    t->arc_needs_helper = 1;
  }
  if(wfm_helper_ensure(herr, sizeof(herr)) == 0) {
    use_helper = 1;
    boot_trace("下载完成后安装（压缩包）%s：wfm-7zip-helper 已就绪（%s）",
               t->name, wfm_helper_elf_found()[0] ? wfm_helper_elf_found()
                                                   : "已在运行");
  } else {
    boot_trace("下载完成后安装（压缩包）%s：wfm-7zip-helper 不可用（%s），%s",
               t->name, herr[0] ? herr : "未运行",
               t->arc_needs_helper ? "该压缩包必须由 helper 解压" :
                                     "回退内置解压");
    if(t->arc_needs_helper) {
      t->pause = 1;
      snprintf(t->err, sizeof(t->err), "压缩包需要 wfm-7zip-helper：%.90s",
               herr[0] ? herr : "不可用");
      return -2;
    }
  }

  if(use_helper) {
    wfm_extract_cb cb;
    int overwrite;
    int hrc;

    memset(&cb, 0, sizeof(cb));
    cb.cancel = arc_extract_cancel;
    cb.progress = arc_extract_progress;
    cb.ctx = t;
    arc_extract_begin(t);
    /* 0.25.0：分卷组可能在下载期间已由后台线程流式解压，这里直接接管结果；
     * 没有流式任务或需要回退时返回 SPLIT_STREAM_NONE，走原来的整包解压。 */
    hrc = split_stream_adopt(t, hcode, sizeof(hcode), hmsg, sizeof(hmsg));
    overwrite = t->overwrite ? 1 : 0;
    if(hrc == SPLIT_STREAM_NONE) {
      boot_trace("下载完成后安装（压缩包）%s：调用 wfm-7zip-helper 解压到 %s%s",
                 t->name, out_dir, overwrite ? "（覆盖已确认）" : "");
      hrc = wfm_helper_extract(final, out_dir, archive_job_id(), t->pwd,
                               overwrite, &cb, hcode, sizeof(hcode), hmsg,
                               sizeof(hmsg));
    }
    arc_extract_end(t);
    if(hrc == WFM_HLP_OK) {
      char rel[384];
      long long pkg_size = 0;
      char pkg_full[1800];
      struct stat pst;

      rel[0] = 0;
      if(t->arc_pkg_rel[0]) {
        snprintf(rel, sizeof(rel), "%s", t->arc_pkg_rel);
        if(snprintf(pkg_full, sizeof(pkg_full), "%s/%s", out_dir, rel) <
             (int)sizeof(pkg_full)) {
          if(stat(pkg_full, &pst) == 0 && S_ISREG(pst.st_mode) &&
             pst.st_size > 0) {
            pkg_size = (long long)pst.st_size;
          } else {
            rel[0] = 0;
          }
        } else {
          rel[0] = 0;
        }
      }
      if(!rel[0]) {
        if(find_largest_pkg(out_dir, rel, sizeof(rel), &pkg_size) != 0) {
          /* 0.24.0：下载/解压已成功，只是包内没有 pkg；不再暂停（否则点继续
           * 重走一遍也无法变出 pkg），任务按普通下载完成并保留解压文件。 */
          t->archive_after = 0;
          t->err[0] = 0;
          boot_trace("下载完成后安装（压缩包）%s：helper 解压完成但目录内未找到"
                     " .pkg/.fpkg，不自动安装（解压文件与原压缩包保留）",
                     t->name);
          return 0;
        }
      }
      boot_trace("下载完成后安装（压缩包）%s：helper 解压完成，最大 pkg %s"
                 "（%lld 字节）",
                 t->name, rel, pkg_size);
      return archive_finish_commit(t, out_dir, rel, pkg_size,
                                   (long long)st.st_size);
    }
    if(hrc == WFM_HLP_PWD_REQUIRED || hrc == WFM_HLP_BAD_PWD) {
      wipe_secret(t->pwd, sizeof(t->pwd));
      t->need_pwd = 1;
      t->pause = 1;
      if(hrc == WFM_HLP_BAD_PWD) {
        snprintf(t->err, sizeof(t->err), "压缩包密码错误，请重新输入密码");
      } else {
        snprintf(t->err, sizeof(t->err), "压缩包已加密，请输入密码");
      }
      boot_trace("下载完成后安装（压缩包）%s：helper 报告 %s，等待重新输入密码",
                 t->name, hrc == WFM_HLP_BAD_PWD ? "密码错误" : "需要密码");
      return -2;
    }
    if(hrc == WFM_HLP_CANCELED) {
      if(t->standby_pause) {
        /* 0.19.0：待机守卫打断了非安全盘（USB 等）上的解压。恢复时允许覆盖
         * 本次解出的半成品并从头重解，不再弹「确认覆盖」。 */
        t->standby_reextract = 1;
        snprintf(t->err, sizeof(t->err),
                 "待机中暂停（解压中断），唤醒后自动重新解压");
      } else if(t->pause) {
        snprintf(t->err, sizeof(t->err),
                 "已暂停（解压中断，继续时重新解压）");
      }
      boot_trace("下载完成后安装（压缩包）%s：helper 解压已中断（%s）", t->name,
                 t->standby_pause ? "待机暂停" :
                 (t->pause ? "暂停" : "取消"));
      return -2;
    }
    if(hrc == WFM_HLP_ERROR &&
       hcode[0] && !strcmp(hcode, "archive_overwrite_required")) {
      t->need_overwrite = 1;
      t->pause = 1;
      snprintf(t->err, sizeof(t->err),
               "解压目录已有同名文件，请确认覆盖后重试");
      boot_trace("下载完成后安装（压缩包）%s：helper 报告解压目录存在同名文件，"
                 "等待用户确认覆盖",
                 t->name);
      return -2;
    }
    if(hrc == WFM_HLP_ERROR && hcode[0] && !strcmp(hcode, "archive_no_space")) {
      snprintf(t->err, sizeof(t->err), "解压空间不足：%.90s",
               hmsg[0] ? hmsg : "磁盘空间不足");
      boot_trace("下载完成后安装（压缩包）%s：helper 报告空间不足（%.80s）",
                 t->name, hmsg[0] ? hmsg : hcode);
      return -3;
    }
    if(hrc == WFM_HLP_ERROR && !t->arc_needs_helper &&
       hcode[0] && !strcmp(hcode, "archive_unsupported_format")) {
      boot_trace("下载完成后安装（压缩包）%s：helper 不支持该格式（%.80s），"
                 "回退内置解压",
                 t->name, hmsg[0] ? hmsg : hcode);
      use_helper = 0;
    } else if(hrc == WFM_HLP_IO && !t->arc_needs_helper) {
      boot_trace("下载完成后安装（压缩包）%s：helper 通信失败（%s：%.80s），"
                 "回退内置解压",
                 t->name, hcode[0] ? hcode : "io", hmsg[0] ? hmsg : "");
      use_helper = 0;
    } else if(t->arc_needs_helper && hrc == WFM_HLP_IO) {
      t->pause = 1;
      snprintf(t->err, sizeof(t->err), "解压压缩包失败（helper 通信）：%.80s",
               hmsg[0] ? hmsg : (hcode[0] ? hcode : "连接中断"));
      boot_trace("下载完成后安装（压缩包）%s：helper 通信失败（%s：%.80s），"
                 "该压缩包需要 helper，任务已暂停",
                 t->name, hcode[0] ? hcode : "io", hmsg[0] ? hmsg : "");
      return -2;
    } else if(use_helper) {
      snprintf(t->err, sizeof(t->err), "解压压缩包失败：%.70s（%.40s）",
               hmsg[0] ? hmsg : "helper 解压失败",
               hcode[0] ? hcode : "archive_extract_failed");
      boot_trace("下载完成后安装（压缩包）%s：helper 解压失败 code=%s msg=%.100s",
                 t->name, hcode[0] ? hcode : "?", hmsg[0] ? hmsg : "");
      return -3;
    }
  }

  if(t->arc_split) {
    t->pause = 1;
    snprintf(t->err, sizeof(t->err), "分卷压缩包需要 wfm-7zip-helper 解压");
    boot_trace("下载完成后安装（分卷）%s：内置解压不支持分卷且 helper 不可用",
               t->name);
    return -2;
  }
  arc_extract_begin(t);
  if(zip_name_is_zip(t->name)) {
    rc = zip_extract_local(final, out_dir, t->id, out_name, sizeof(out_name),
                           &out_size, aerr, sizeof(aerr));
  } else {
    rc = rar_extract_local(final, out_dir, t->id, out_name, sizeof(out_name),
                           &out_size, aerr, sizeof(aerr));
  }
  arc_extract_end(t);
  if(rc == RAR_RUN_NOPKG) {
    /* 0.24.0：同预检——没有 pkg 的压缩包按普通文件下载完成，不解压不安装，
     * 原压缩包保留；不再暂停等用户继续后重复暂停。 */
    t->archive_after = 0;
    t->err[0] = 0;
    boot_trace("下载完成后安装（压缩包）%s：内置解压检查确认包内无 .pkg/.fpkg，"
               "不自动安装（原压缩包保留）",
               t->name);
    return 0;
  }
  if(rc != RAR_RUN_OK) {
    snprintf(t->err, sizeof(t->err), "解压压缩包失败：%.100s",
             aerr[0] ? aerr : "内置解压器不支持该压缩包");
    boot_trace("下载完成后安装（压缩包）%s：本地解压失败（%s）", t->name,
               aerr[0] ? aerr : "未知原因");
    return -3;
  }
  return archive_finish_commit(t, out_dir, out_name, out_size,
                               (long long)st.st_size);
}

/* 0.17.8 分卷收尾入口：各卷下载完成后先登记 ready，最后一卷（所有同组
 * 任务都已下载完成）被选举出来执行 helper 解压。同一时间只允许一个解压。 */
static int
dl_archive_after_finish(dl_task *t) {
  int elected = 0;
  int rc;

  if(!t || !t->archive_after || t->fallback_pkg[0]) {
    return 0;
  }
  if(!t->arc_split) {
    return dl_archive_after_finish_inner(t);
  }
  pthread_mutex_lock(&g_lock);
  t->arc_split_ready = 1;
  /* 0.25.0：首卷（7z 还要等末卷）就绪就起后台流式解压，和后续卷下载重叠。 */
  split_stream_maybe_start_locked(t);
  if(g_arc_split_busy == 0 && arc_split_all_ready_locked(t)) {
    g_arc_split_busy = t->id;
    elected = 1;
  }
  pthread_mutex_unlock(&g_lock);
  if(!elected) {
    return 0;
  }
  rc = dl_archive_after_finish_inner(t);
  pthread_mutex_lock(&g_lock);
  if(g_arc_split_busy == t->id) {
    g_arc_split_busy = 0;
  }
  pthread_mutex_unlock(&g_lock);
  return rc;
}

static void *
dl_worker(void *arg) {
  dl_task *t = (dl_task *)arg;
  int rc = -1;
  int attempt;
  int max_attempts = task_src(t) == DL_SRC_BAIDU ? 6 : 4;
  /* 0.14.0 安装测试：完成后在锁外触发，失败不影响下载结果。 */
  int done_id = 0;
  int done_notkept = 0;
  int done_is_after = 0;
  int done_arc_split = 0;
  int done_skip = 0;
  char done_dir[300];
  char done_name[512];
  char done_fb[1024];
  char done_tname[512];
  char done_why[64];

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

  /* 0.30.2：下载字节已全部落盘。后面如果还有解压/安装等收尾（压缩包、分卷最后
   * 一卷、单卷存储直装），先置 dl_finished 让页面把这一行显示成已完成；收尾
   * 进度仍在队列下方的解压/安装提示里。任务状态本身仍由收尾流程落定，调度、
   * 续传与持久化都不变。 */
  if(rc == 0) {
    pthread_mutex_lock(&g_lock);
    t->dl_finished = 1;
    pthread_mutex_unlock(&g_lock);
  }

  /* 0.22.0：单卷存储模式压缩包完整下载完成后，不解压，直接以包内 pkg 偏移
   * 映射发起安装（仅先下后装，或自动选择下包太小/无 Range 时会走到这里；
   * 省空间开启时安装数据拉完后删除原压缩包）。 */
  if(rc == 0 && t->arc_store_direct) {
    (void)dl_store_direct_install(t);
  }

  /* 0.17.5：压缩包普通下载完成后的本地全量解压收尾（解压 → 删原包 → 交给
   * 安装分支安装最大 pkg）。0.17.6 起由 helper 优先完成，暂停/取消由
   * dl_archive_after_finish 自己置好 flags（仅用户取消时 pause 保持 0）。 */
  if(rc == 0 && t->archive_after && !t->fallback_pkg[0]) {
    int frc = dl_archive_after_finish(t);

    if(frc == -2) {
      rc = -2;
    } else if(frc != 0) {
      rc = -3;
    }
  }

  /* 0.24.0 只自动安装基本游戏本体：普通 .pkg/.fpkg 下载完成（含“文件已存在，
   * 跳过”）后按本地文件头再判定一次类型与安装状态。已由本次流式安装接手的
   * 不再复查，避免 PS5 装完把“已安装”误报成跳过。 */
  if(rc == 0 && !t->inst_skip && !t->notkept && auto_install_on() &&
     inst_pkg_name(t->name) && !inst_stream_owned(t->id)) {
    char full[1024];
    char why[160];

    if(path_join(full, sizeof(full), t->dir, t->name, "") == 0 &&
       dl_pkg_skip_local(full, 0, 0, why, sizeof(why))) {
      t->inst_skip = 1;
      snprintf(t->inst_skip_why, sizeof(t->inst_skip_why), "%.40s", why);
      boot_trace("下载完成后自动安装 %s：%s，跳过自动安装（只自动安装游戏本体；"
                 "安装包保留）", t->name, why);
    }
  }

  done_dir[0] = 0;
  done_name[0] = 0;
  done_fb[0] = 0;
  done_tname[0] = 0;
  done_why[0] = 0;
  pthread_mutex_lock(&g_lock);
  if(rc == 0) {
    /* Finished before the pause landed (the worker holds the lock here, so a
     * pause that raced it lost). Report done, not paused: the file is complete.
     * 省空间边下边装完成没有安装包文件，记成独立的 DL_INSTALLED。 */
    t->state = t->notkept ? DL_INSTALLED : DL_DONE;
    t->dl_finished = 0;
    t->standby_pause = 0;
    t->standby_reextract = 0;
    if(t->inst_skip && t->inst_skip_why[0]) {
      snprintf(t->err, sizeof(t->err), "%s，已跳过自动安装，%s",
               t->inst_skip_why,
               t->fallback_is_after ? "解压出的安装包保留" : "下载文件保留");
    }
    /* clear_archive_secret 会清 arc_split，删源包前先记下本任务是否分卷成员。 */
    done_arc_split = t->arc_split;
    clear_archive_secret(t);
    done_id = t->id;
    done_notkept = t->notkept;
    done_skip = t->inst_skip;
    snprintf(done_why, sizeof(done_why), "%s", t->inst_skip_why);
    snprintf(done_dir, sizeof(done_dir), "%s", t->dir);
    snprintf(done_name, sizeof(done_name), "%s", t->name);
    snprintf(done_fb, sizeof(done_fb), "%s", t->fallback_pkg);
    done_is_after = t->fallback_is_after;
    snprintf(done_tname, sizeof(done_tname), "%s", t->name);
  } else if(t->pause) {
    /* Paused: the .part stays so the user can continue later. */
    int resume = t->arc_split_resume;
    int standby = t->standby_pause;

    t->state = DL_PAUSED;
    t->dl_finished = 0;
    t->pause = 0;
    t->cancel = 0;
    t->arc_split_resume = 0;
    /* 0.28.0：暂停不通知 helper 取消，该组正在等待缺卷的流式任务保持运行，
     * 解压进度继续显示（等待下载恢复）；取消/失败分支以及 dl_cancel 才结束它。 */
    if(resume && !t->need_pwd && !t->need_overwrite) {
      t->state = DL_QUEUED;
      t->err[0] = 0;
      t->standby_pause = 0;
      t->standby_reextract = 0;
    } else if(standby) {
      /* 待机守卫触发的暂停：文案交给守卫/解压分支，唤醒后自动恢复。 */
      if(t->standby_reextract) {
        snprintf(t->err, sizeof(t->err),
                 "待机中暂停（解压中断），唤醒后自动重新解压");
      } else {
        snprintf(t->err, sizeof(t->err), "待机中暂停，唤醒后自动继续");
      }
    } else if(!t->err[0]) {
      snprintf(t->err, sizeof(t->err), "已暂停");
    }
  } else if(t->cancel || rc == -2) {
    t->state = DL_CANCELED;
    t->dl_finished = 0;
    t->standby_pause = 0;
    t->standby_reextract = 0;
    split_stream_cancel_task_locked(t);
    clear_archive_secret(t);
    if(!t->err[0]) {
      snprintf(t->err, sizeof(t->err), "已取消");
    }
    /* The worker is the last owner of the files: dl_cancel only flags the task
     * and leaves deletion here, after the descriptor is closed. */
    drop_partials(t);
    boot_trace("任务 #%d 已取消，.part / .part.map 已清理", t->id);
  } else {
    t->state = DL_FAILED;
    t->dl_finished = 0;
    t->standby_pause = 0;
    t->standby_reextract = 0;
    split_stream_cancel_task_locked(t);
    clear_archive_secret(t);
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

  /* 压缩包压缩模式：解压期间 PS5 已因超时/中断放弃流式安装，但完整内嵌 PKG
   * 已落盘。这里转为「下载后本地安装」并挂省空间监视，绝不留着 PKG 却标已装。 */
  if(done_id && done_fb[0]) {
    const char *slash = strrchr(done_fb, '/');
    const char *fb_name = (slash && slash[1]) ? slash + 1 : done_fb;
    char ierr[200];
    int started_ok;
    int i;

    /* 0.24.0：DL_INSTALLED 已经在上面的 save_locked 落到 downloads.txt；现在才删
     * 原压缩包/分卷，避免“删包后、存状态前”掉电导致重启整包重下。 */
    if(done_is_after) {
      archive_remove_sources(t, done_arc_split);
    }
    if(done_skip) {
      /* 0.24.0：解压出的 pkg 判为非游戏本体或基本游戏已安装。原压缩包/分卷
       * 已按正常收尾在状态落盘后删除，解压出的 pkg 保留，不再调安装器。 */
      boot_trace("下载完成后安装（%s）%s：%s，已跳过自动安装，解压出的 %s 保留",
                 done_arc_split ? "分卷" : "压缩包", done_tname,
                 done_why[0] ? done_why : "已跳过自动安装", done_fb);
      return NULL;
    }
    ierr[0] = 0;
    started_ok = inst_start_file(done_fb, fb_name, done_id, ierr,
                                 sizeof(ierr)) == 0;
    pthread_mutex_lock(&g_lock);
    for(i = 0; i < g_count; i++) {
      if(g_task[i].id == done_id) {
        break;
      }
    }
    if(i < g_count) {
      if(started_ok) {
        g_task[i].state = DL_INSTALLED;
        g_task[i].notkept = 1;
        if(done_is_after) {
          snprintf(g_task[i].err, sizeof(g_task[i].err),
                   "压缩包全部文件已解压并自动安装最大 pkg（其它解压文件保留）");
        } else {
          snprintf(g_task[i].err, sizeof(g_task[i].err),
                   "边下边装超时已自动转为本地安装（解压出的安装包在同目录）");
        }
      } else {
        g_task[i].state = DL_FAILED;
        if(done_is_after) {
          snprintf(g_task[i].err, sizeof(g_task[i].err),
                   "压缩包已解压但自动安装未启动（%.70s），安装包已保留",
                   ierr[0] ? ierr : "安装器忙");
        } else {
          snprintf(g_task[i].err, sizeof(g_task[i].err),
                   "边下边装超时且自动本地安装未启动（%.70s），解压出的安装包已留在同目录",
                   ierr[0] ? ierr : "安装器忙");
        }
      }
    }
    save_locked();
    pthread_mutex_unlock(&g_lock);

    if(started_ok) {
      boot_trace("%s：已对本机文件 %s 发起安装",
                 done_is_after ? "下载完成后安装（压缩包）" :
                                 "压缩包边下边装回退",
                 done_fb);
      post_inst_watch_start(done_id, done_fb, done_tname, done_is_after);
    } else {
      boot_trace("%s：自动本地安装 %s 启动失败：%s（文件已保留）",
                 done_is_after ? "下载完成后安装（压缩包）" :
                                 "压缩包边下边装回退",
                 done_fb, ierr);
    }
    return NULL;
  }

  /* 0.14.0 安装调用测试：只对下载完成的 .pkg / .fpkg 生效，走完 dl_attempt
   * 之后才发生，看不见下载过程；启动失败只记日志，任务仍然是已完成。 */
  if(done_id && inst_pkg_name(done_name)) {
    int auto_inst;

    pthread_mutex_lock(&g_lock);
    auto_inst = (g_inst_after || g_stream_install) ? 1 : 0;
    pthread_mutex_unlock(&g_lock);
    if(done_notkept) {
      /* 省空间：安装器在下载过程中已接手，磁盘上没有整包文件可再装。 */
      boot_trace("边下边装（省空间）: 下载完成 %s，未保留安装包（临时分块由"
                 "回环源继续清理）",
                 done_name);
    } else if(inst_stream_owned(done_id)) {
      /* 边下边装：安装器在下载过程中就已发起并在读这个文件，不再调第二次。 */
      boot_trace("边下边装: 下载完成 %s，安装器由流式安装接手", done_name);
    } else if(done_skip) {
      /* 0.24.0：非游戏本体、基本游戏已安装或无法识别类型：下载已完成，
       * 跳过自动安装并保留安装包。 */
      boot_trace("下载完成后自动安装: %s，跳过 %s 安装，安装包保留",
                 done_why[0] ? done_why : "已跳过自动安装", done_name);
    } else {
      char full[1024];
      char ierr[200];

      if(!auto_inst) {
        boot_trace("安装方式: %s 下载完成，未开启下载后自动安装，安装包保留",
                   done_name);
      } else if(path_join(full, sizeof(full), done_dir, done_name, "") == 0) {
        if(inst_start_file(full, done_name, done_id, ierr, sizeof(ierr)) != 0) {
          boot_trace("下载完成后自动安装: 启动失败 %s: %s", done_name, ierr);
        } else {
          boot_trace("下载完成后自动安装: 已发起 %s 的安装%s", done_name,
                     dl_stream_trim_enabled()
                       ? "（省空间已开启，PS5 拉取完成后删除原文件）"
                       : "");
          post_inst_watch_start(done_id, full, done_name, 0);
        }
      }
    }
  }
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
  int started_any;

  /* 0.30.1：批量入队（一次加一组文件）期间不调度，等全部入队后再统一决策，
   * 否则先加进来的分卷会被顺序闸门当成没有前序卷而抢跑。 */
  if(g_pump_hold > 0) {
    return;
  }
  recount_running_locked();
  for(;;) {
    started_any = 0;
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
      /* 0.25.0 分卷边下边解：同组分卷按序下载，7z 先末卷再 1..N-1。 */
      if(arc_split_stream_gate_locked(t)) {
        continue;
      }
      /* 0.19.0 待机守卫：静默期间不启动非安全盘（USB 等）的排队任务，等唤醒
       * 并过了宽限期后再启动，避免刚暂停一个又起一个。 */
      if(g_standby_quiet && !storage_is_safe(t->dir)) {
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
      t->dl_finished = 0;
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
      started_any = 1;
    }
    /* 0.30.1：任务数组顺序不定，前面被闸门挡住的任务可能在后面的前序卷
     * 启动之后才满足条件；一趟只扫一次会让空出的并发槽等到下一次事件，
     * 所以只要本趟启动过任务就再扫一趟，直到没有任务可启动。 */
    if(!started_any) {
      break;
    }
  }
}

/* 0.30.1：批量入队。成组的文件（例如一次勾选展开的一整个分卷目录）逐个
 * dl_add 时，中间不让 pump_locked 决策；否则先入队的卷会在同组其它卷还
 * 不存在时被顺序闸门当成首卷放行，下载顺序就乱了。全部入队后由
 * dl_batch_end 统一调度一次。可嵌套；期间的其它调度请求一并推迟到最外层
 * end。 */
void
dl_batch_begin(void) {
  pthread_mutex_lock(&g_lock);
  g_pump_hold++;
  pthread_mutex_unlock(&g_lock);
}

void
dl_batch_end(void) {
  pthread_mutex_lock(&g_lock);
  if(g_pump_hold > 0) {
    g_pump_hold--;
  }
  if(g_pump_hold == 0) {
    pump_locked();
    save_locked();
  }
  pthread_mutex_unlock(&g_lock);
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
  /* 0.24.0：内置解压回退也向页面回报进度（helper 走 PROGRESS 回调）。 */
  rar_set_extract_progress(arc_extract_progress_local);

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
  /* 上次崩溃/断电留下的省空间临时分块目录：开机时没有任何安装会话，全部
   * 清掉（进程正常退出时由 inst_shutdown 清，这里兜底）。 */
  {
    int ci;

    for(ci = 0; ci < g_count; ci++) {
      char td[1024];

      if(g_task[ci].id &&
         snprintf(td, sizeof(td), "%s/.pandl-trim-%d", g_task[ci].dir,
                  g_task[ci].id) > 0) {
        inst_trim_drop(td);
      }
    }
  }
  if(mkdirs(g_dir) == 0 && !strcmp(g_dir, DL_DEFAULT_DIR)) {
    /* Our own folder, and one an earlier version created 0755 (mkdir minus the
     * umask). Fix it on boot so an upgrade does not leave the download folder
     * the only thing under /data/homebrew that other tools cannot write into.
     * Only the default path is touched: a directory the user typed is theirs. */
    char io[1024];

    chmod(storage_io(g_dir, io, sizeof(io)), 0777);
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
  {
    char io[1024];

    chmod(storage_io(dir, io, sizeof(io)), 0777);
  }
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
    e->notkept = 0;
    e->standby_pause = 0;
    e->standby_reextract = 0;
    clear_archive_secret(e);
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

/* ---------------------------------------------------- 0.19.0 待机守卫 */

int
dl_standby_mode(void) {
  int n;

  pthread_mutex_lock(&g_lock);
  n = g_standby_mode;
  pthread_mutex_unlock(&g_lock);
  return n;
}

int
dl_set_standby_mode(int mode) {
  int before;

  if(mode < 0) {
    mode = 0;
  } else if(mode > 2) {
    mode = 2;
  }
  pthread_mutex_lock(&g_lock);
  before = g_standby_mode;
  g_standby_mode = mode;
  if(g_standby_mode != before) {
    save_settings();
  }
  mode = g_standby_mode;
  pthread_mutex_unlock(&g_lock);
  return mode;
}

void
dl_power_running(int *safe, int *unsafe, int *waiting) {
  int s = 0;
  int u = 0;
  int w = 0;
  int i;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < g_count; i++) {
    const dl_task *t = &g_task[i];

    if(!t->id) {
      continue;
    }
    /* 0.24.1：压缩包等密码 / 等覆盖确认的暂停任务也要保活——主机停在 500
     * 页面才可访问，用户才来得及输入。它们不是 DL_RUNNING，不单独计数就会被
     * 当成“没有进行中的任务”，约 1 分钟后落 300 断网。 */
    if(t->state == DL_PAUSED && (t->need_pwd || t->need_overwrite)) {
      w++;
      continue;
    }
    if(t->state != DL_RUNNING) {
      continue;
    }
    if(storage_is_safe(t->dir)) {
      s++;
    } else {
      u++;
    }
  }
  pthread_mutex_unlock(&g_lock);
  if(safe) {
    *safe = s;
  }
  if(unsafe) {
    *unsafe = u;
  }
  if(waiting) {
    *waiting = w;
  }
}

void
dl_standby_guard(int quiet) {
  int i;
  int n = 0;
  int resumed = 0;
  int was_quiet;

  pthread_mutex_lock(&g_lock);
  was_quiet = g_standby_quiet;
  g_standby_quiet = quiet ? 1 : 0;
  if(quiet) {
    for(i = 0; i < g_count; i++) {
      dl_task *t = &g_task[i];

      if(!t->id || t->state != DL_RUNNING) {
        continue;
      }
      if(storage_is_safe(t->dir)) {
        continue;
      }
      /* 已经交给 Sony 安装器的任务（下载后自动安装 / 压缩包最大 pkg /
       * 边下边装）按用户决定保活到装完，不暂停；安装结束后若任务仍在运行，
       * 下一秒会被暂停。 */
      if(inst_task_busy(t->id)) {
        continue;
      }
      /* 用户正在取消（cancel 已置而 pause 未置）不要改成暂停，否则取消会被
       * 误当成可恢复的暂停。 */
      if(t->cancel && !t->pause && !t->standby_pause) {
        continue;
      }
      if(!t->standby_pause) {
        int j;
        int listed = 0;

        t->standby_pause = 1;
        for(j = 0; j < g_standby_n; j++) {
          if(g_standby_ids[j] == t->id) {
            listed = 1;
            break;
          }
        }
        if(!listed && g_standby_n < DL_MAX) {
          g_standby_ids[g_standby_n++] = t->id;
        }
        boot_trace("待机守卫：任务 #%d %s 在非安全盘（%s），待机前暂停并关闭文件",
                   t->id, t->name, t->dir);
      }
      t->pause = 1;
      t->cancel = 1;
    }
    pthread_mutex_unlock(&g_lock);
    return;
  }

  /* 唤醒后：名单里由待机暂停的任务，等盘挂好逐个恢复。 */
  for(i = 0; i < g_standby_n; i++) {
    int id = g_standby_ids[i];
    int j;
    dl_task *t = NULL;

    for(j = 0; j < g_count; j++) {
      if(g_task[j].id == id) {
        t = &g_task[j];
        break;
      }
    }
    if(!t) {
      continue;
    }
    if(!t->standby_pause) {
      /* 用户已手动暂停/继续/取消，不再自动恢复。 */
      continue;
    }
    if(t->state == DL_RUNNING) {
      /* 暂停请求还在路上（worker 还没落到 DL_PAUSED）：保留在名单里。 */
      g_standby_ids[n++] = id;
      continue;
    }
    if(t->state == DL_PAUSED) {
      if(!storage_dir_ready(t->dir)) {
        /* 盘还没回来（USB 重新挂载中）：下一轮再试。 */
        g_standby_ids[n++] = id;
        continue;
      }
      t->state = DL_QUEUED;
      t->pause = 0;
      t->cancel = 0;
      t->standby_pause = 0;
      if(t->standby_reextract) {
        /* 待机打断过解压：半成品是本任务刚解出来的，恢复时允许覆盖重解。 */
        t->overwrite = 1;
        t->standby_reextract = 0;
      }
      t->err[0] = 0;
      boot_trace("待机守卫：唤醒后自动继续任务 #%d %s（%s）", t->id, t->name,
                 t->dir);
      resumed++;
      continue;
    }
    /* DONE / CANCELED / FAILED 等：清掉待机标记，不再恢复。 */
    t->standby_pause = 0;
    t->standby_reextract = 0;
  }
  g_standby_n = n;
  if(resumed || (!was_quiet && !quiet)) {
    pump_locked();
  }
  if(resumed) {
    save_locked();
  }
  pthread_mutex_unlock(&g_lock);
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
    /* 用户手动暂停/取消：清掉待机标记，唤醒后不要自动恢复。 */
    t->standby_pause = 0;
    t->standby_reextract = 0;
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
      int was_space = t->arc_space_pause;

      t->state = DL_QUEUED;
      t->pause = 0;
      t->cancel = 0;
      t->arc_split_resume = 0;
      t->arc_space_pause = 0;
      t->standby_pause = 0;
      t->standby_reextract = 0;
      t->err[0] = 0;
      n++;
      /* 0.24.0：空间不足是整组一起暂停的，点任意一卷的「继续」就把同组其它
       * 被空间暂停的卷一起带回队列并重做空间预检，不必逐卷点。 */
      if(was_space) {
        arc_split_info me;

        if(arc_split_detect_locked(t, &me)) {
          int j;

          for(j = 0; j < g_count; j++) {
            dl_task *e = &g_task[j];

            if(!e->id || e == t || strcmp(e->dir, t->dir) != 0) {
              continue;
            }
            if(!arc_split_same_group(&me, e->name, NULL)) {
              continue;
            }
            if(e->state != DL_PAUSED || !e->arc_space_pause) {
              continue;
            }
            e->state = DL_QUEUED;
            e->pause = 0;
            e->cancel = 0;
            e->arc_split_resume = 0;
            e->arc_space_pause = 0;
            e->standby_pause = 0;
            e->standby_reextract = 0;
            e->err[0] = 0;
            n++;
          }
        }
      }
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
    t->standby_pause = 0;
    t->standby_reextract = 0;
    /* 0.28.0：单个取消 / 全部取消立即结束该组的流式解压：暂停中的任务没有 worker
     * 走到收尾分支，必须在这里通知 helper（运行中的任务也会在收尾时再调一次）。 */
    split_stream_cancel_task_locked(t);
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
      clear_archive_secret(t);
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
dl_archive_secret(int id, const char *password, int overwrite, char *err,
                  size_t cap) {
  size_t plen = password ? strlen(password) : 0;
  int i;

  if(err && cap) {
    err[0] = 0;
  }
  if(id <= 0) {
    snprintf(err, cap, "任务 id 无效");
    return -1;
  }
  if(plen > 256) {
    snprintf(err, cap, "密码过长（上限 256 字节）");
    return -1;
  }
  pthread_mutex_lock(&g_lock);
  for(i = 0; i < g_count; i++) {
    dl_task *t = &g_task[i];

    if(t->id != id) {
      continue;
    }
    if(t->state != DL_PAUSED || (!t->need_pwd && !t->need_overwrite)) {
      snprintf(err, cap, "任务不在等待压缩包密码或覆盖确认");
      pthread_mutex_unlock(&g_lock);
      return -1;
    }
    if(t->need_pwd && plen == 0) {
      snprintf(err, cap, "请输入压缩包密码");
      pthread_mutex_unlock(&g_lock);
      return -1;
    }
    if(plen > 0) {
      wipe_secret(t->pwd, sizeof(t->pwd));
      memcpy(t->pwd, password, plen);
      t->pwd[plen] = 0;
      t->need_pwd = 0;
    }
    if(overwrite) {
      t->overwrite = 1;
      t->need_overwrite = 0;
    }
    /* 0.17.9：分卷组共用同一密码/覆盖确认。给一个分卷提交后同步填充同组
     * 其它等待中的分卷并恢复排队，避免逐卷重复弹窗。 */
    if(plen > 0 || overwrite) {
      arc_split_info me;

      if(arc_split_detect_locked(t, &me)) {
        int j;

        for(j = 0; j < g_count; j++) {
          dl_task *e = &g_task[j];
          int waiting;

          if(!e->id || e == t || strcmp(e->dir, t->dir) != 0) {
            continue;
          }
          if(!arc_split_same_group(&me, e->name, NULL)) {
            continue;
          }
          if(e->state == DL_DONE || e->state == DL_INSTALLED ||
             e->state == DL_CANCELED || e->state == DL_FAILED) {
            continue;
          }
          waiting = e->need_pwd || e->need_overwrite;
          if(plen > 0 && !e->pwd[0]) {
            memcpy(e->pwd, password, plen);
            e->pwd[plen] = 0;
          }
          if(plen > 0) {
            e->need_pwd = 0;
          }
          if(overwrite) {
            e->overwrite = 1;
            e->need_overwrite = 0;
          }
          if(waiting && !e->need_pwd && !e->need_overwrite) {
            e->err[0] = 0;
            if(e->state == DL_RUNNING) {
              /* 运行中的卷不能直接清 pause/cancel：置 pause+cancel 让传输
               * 停下，worker 走暂停分支看到 arc_split_resume 再回队列继续；
               * 否则 rc=-2 且 pause=0 会被误当取消。 */
              e->pause = 1;
              e->cancel = 1;
              e->arc_split_resume = 1;
            } else {
              e->cancel = 0;
              e->pause = 0;
              e->standby_pause = 0;
              e->standby_reextract = 0;
              if(e->state == DL_PAUSED || e->state == DL_QUEUED) {
                e->state = DL_QUEUED;
              }
            }
          }
        }
        pump_locked();
      }
    }
    if(!t->need_pwd && !t->need_overwrite) {
      t->err[0] = 0;
      t->pause = 0;
      t->cancel = 0;
      t->standby_pause = 0;
      t->standby_reextract = 0;
      t->state = DL_QUEUED;
      pump_locked();
      save_locked();
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
  }
  pthread_mutex_unlock(&g_lock);
  snprintf(err, cap, "任务不存在");
  return -1;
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
    t->notkept = 0;
    t->standby_pause = 0;
    t->standby_reextract = 0;
    clear_archive_secret(t);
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
dl_task_file(int id, char *path, size_t cap, char *name, size_t ncap) {
  int i;
  int rc = -1;

  if(id <= 0 || !path || !cap) {
    return -1;
  }
  pthread_mutex_lock(&g_lock);
  for(i = 0; i < g_count; i++) {
    dl_task *t = &g_task[i];
    struct stat st;
    char full[1024];

    if(t->id != id) {
      continue;
    }
    if(t->state == DL_DONE &&
       path_join(full, sizeof(full), t->dir, t->name, "") == 0 &&
       stat(full, &st) == 0 && st.st_size > 0) {
      snprintf(path, cap, "%s", full);
      if(name && ncap) {
        snprintf(name, ncap, "%s", t->name);
      }
      rc = 0;
    }
    break;
  }
  pthread_mutex_unlock(&g_lock);
  return rc;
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
       t->state == DL_MISSING || t->state == DL_INSTALLED) {
      clear_archive_secret(t);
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
dl_bd_conns(void) {
  int n;

  pthread_mutex_lock(&g_lock);
  n = g_bd_conns;
  pthread_mutex_unlock(&g_lock);
  return n;
}

int
dl_set_bd_conns(int n) {
  int before;

  pthread_mutex_lock(&g_lock);
  before = g_bd_conns;
  set_conns_value(&g_bd_conns, n);
  if(g_bd_conns != before) {
    save_settings();
  }
  n = g_bd_conns;
  pthread_mutex_unlock(&g_lock);
  return n;
}

/* 0.31.6 夸克 / 直链单文件连接数读写（与 dl_bd_conns 同构）。 */
int
dl_q_conns(void) {
  int n;

  pthread_mutex_lock(&g_lock);
  n = g_q_conns;
  pthread_mutex_unlock(&g_lock);
  return n;
}

int
dl_set_q_conns(int n) {
  int before;

  pthread_mutex_lock(&g_lock);
  before = g_q_conns;
  set_conns_value(&g_q_conns, n);
  if(g_q_conns != before) {
    save_settings();
  }
  n = g_q_conns;
  pthread_mutex_unlock(&g_lock);
  return n;
}

int
dl_link_conns(void) {
  int n;

  pthread_mutex_lock(&g_lock);
  n = g_link_conns;
  pthread_mutex_unlock(&g_lock);
  return n;
}

int
dl_set_link_conns(int n) {
  int before;

  pthread_mutex_lock(&g_lock);
  before = g_link_conns;
  set_conns_value(&g_link_conns, n);
  if(g_link_conns != before) {
    save_settings();
  }
  n = g_link_conns;
  pthread_mutex_unlock(&g_lock);
  return n;
}

/* 0.31.6：按任务来源取单文件连接数——百度 bd_conns、夸克 q_conns、直链
 * link_conns，三者默认都是 8、页面可调 1–16。 */
static int
task_conns(const dl_task *t) {
  int src = task_src(t);

  if(src == DL_SRC_BAIDU) {
    return dl_bd_conns();
  }
  if(src == DL_SRC_LINK) {
    return dl_link_conns();
  }
  return dl_q_conns();
}

int
dl_stream_enabled(void) {
  int on;

  pthread_mutex_lock(&g_lock);
  on = g_stream_install;
  pthread_mutex_unlock(&g_lock);
  return on;
}

int
dl_set_stream(int on) {
  int changed = 0;

  /* 0.22.0：自动选择与先下后装二选一，勾选一个自动取消另一个；两项都没选
   * 时省空间隐藏且不生效，一并清掉。 */
  pthread_mutex_lock(&g_lock);
  if(on) {
    if(!g_stream_install || g_inst_after) {
      changed = 1;
    }
    g_stream_install = 1;
    g_inst_after = 0;
  } else if(g_stream_install) {
    g_stream_install = 0;
    changed = 1;
  }
  if(!g_stream_install && !g_inst_after && g_trim_install) {
    g_trim_install = 0;
    changed = 1;
  }
  if(changed) {
    save_settings();
  }
  on = g_stream_install;
  pthread_mutex_unlock(&g_lock);
  return on;
}

int
dl_stream_trim_enabled(void) {
  int on;

  pthread_mutex_lock(&g_lock);
  on = g_trim_install && (g_stream_install || g_inst_after);
  pthread_mutex_unlock(&g_lock);
  return on;
}

int
dl_set_stream_trim(int on) {
  int before;

  pthread_mutex_lock(&g_lock);
  if(on && !g_stream_install && !g_inst_after) {
    /* 两种安装方式都没选时省空间隐藏且不生效（页面此时不显示该复选框）。 */
    on = 0;
  }
  before = g_trim_install;
  g_trim_install = on ? 1 : 0;
  if(g_trim_install != before) {
    save_settings();
  }
  on = g_trim_install;
  pthread_mutex_unlock(&g_lock);
  return on;
}

int
dl_inst_after_enabled(void) {
  int on;

  pthread_mutex_lock(&g_lock);
  on = g_inst_after;
  pthread_mutex_unlock(&g_lock);
  return on;
}

int
dl_set_inst_after(int on) {
  int changed = 0;

  /* 同 dl_set_stream：二选一，取消唯一选中项同时清掉省空间。 */
  pthread_mutex_lock(&g_lock);
  if(on) {
    if(!g_inst_after || g_stream_install) {
      changed = 1;
    }
    g_inst_after = 1;
    g_stream_install = 0;
  } else if(g_inst_after) {
    g_inst_after = 0;
    changed = 1;
  }
  if(!g_stream_install && !g_inst_after && g_trim_install) {
    g_trim_install = 0;
    changed = 1;
  }
  if(changed) {
    save_settings();
  }
  on = g_inst_after;
  pthread_mutex_unlock(&g_lock);
  return on;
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
    case DL_INSTALLED: return "installed";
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
         "\"bd_conns\":%d,\"q_conns\":%d,\"link_conns\":%d,"
         "\"stream\":%d,\"trim\":%d,\"inst_after\":%d,"
         "\"standby\":%d,\"power_state\":%d,\"power_keep\":%d,"
         "\"power_supported\":%d,"
         "\"running_drive\":%d,\"running_link\":%d,\"running_baidu\":%d,"
         "\"tasks\":[",
         g_limit[0], g_limit[1], g_limit[2], g_bd_conns, g_q_conns, g_link_conns,
         g_stream_install,
         g_trim_install, g_inst_after, g_standby_mode,
         power_current_state(), power_keeping(), power_keep_supported(),
         g_running[0], g_running[1], g_running[2]) < 0) {
    return -1;
  }
  pthread_mutex_lock(&g_lock);
  for(i = 0; i < g_count; i++) {
    dl_task *t = &g_task[i];
    int exists = -1;
    const char *err_out;
    char skip_note[160];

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
      /* 0.30.4：分卷流式解压的进度以 split_stream_job 为准，输出给当前镜像
       * 分卷（anchor_id）。刚下完的卷其 worker 收尾会清掉任务上的解压字段，
       * 这里直接取 job 状态，页面提示不会因为切换分卷而闪掉或停在首卷。 */
      int ext_on = t->arc_extracting;
      long long ex_d = t->arc_ex_done;
      long long ex_t = t->arc_ex_total;
      int si;

      for(si = 0; si < SPLIT_STREAM_MAX; si++) {
        split_stream_job *sj = &g_split_stream[si];

        if(sj->used && sj->state == SPLIT_STREAM_RUNNING && !sj->adopted &&
           sj->anchor_id == t->id) {
          ext_on = 1;
          ex_d = sj->ex_done;
          ex_t = sj->ex_total;
          break;
        }
      }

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
      /* 0.31.1：pkg 预检判定「跳过边下边装/自动安装」（如 PS5 已安装同一游戏、
       * 非游戏本体）时，原因原先只写进 boot.log，下载中页面上看不出来，容易被
       * 当成边下边装失效或来源页差异。这里仅在任务行错误字段为空且仍在运行时
       * 把跳过原因作为临时提示输出，不改 t->err（完成态的说明由 err 另行写入）。 */
      err_out = t->err;
      if(t->state == DL_RUNNING && !t->err[0] && t->inst_skip &&
         t->inst_skip_why[0]) {
        snprintf(skip_note, sizeof(skip_note),
                 "%s，已跳过自动安装（仅下载并保留文件）", t->inst_skip_why);
        err_out = skip_note;
      }
      if(app(out, cap, &used,
             "{\"id\":%d,\"state\":\"%s\",\"src\":\"%s\",\"attempts\":%d,"
             "\"done\":%lld,\"total\":%lld,\"speed\":%lld,\"exists\":%s,"
             "\"extracting\":%s,\"ex_done\":%lld,\"ex_total\":%lld,"
             "\"dl_done\":%s,\"name\":",
             t->id, state_name(t->state),
             task_src(t) == DL_SRC_DRIVE   ? "drive"
             : task_src(t) == DL_SRC_BAIDU ? "baidu"
                                           : "link",
             t->attempts,
             t->done, t->total,
             speed, exists < 0 ? "null" : (exists ? "true" : "false"),
             ext_on ? "true" : "false",
             ex_d, ex_t,
             t->dl_finished ? "true" : "false") < 0 ||
         jstr(out, cap, &used, t->name) < 0 ||
         app(out, cap, &used, ",\"dir\":") < 0 ||
         jstr(out, cap, &used, t->dir) < 0 ||
         app(out, cap, &used, ",\"url\":") < 0 ||
         jstr(out, cap, &used, t->url) < 0 ||
         app(out, cap, &used,
             ",\"need_pwd\":%s,\"need_overwrite\":%s,\"err\":",
             t->need_pwd ? "true" : "false",
             t->need_overwrite ? "true" : "false") < 0 ||
         jstr(out, cap, &used, err_out) < 0 ||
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

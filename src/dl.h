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
/* 0.15.0 省空间边下边装完成：安装由流式安装接手，安装包没有保留在磁盘上。
 * 它既不是"已完成"（没有文件可播放/可再装），也不是"文件已被删除"（不是
 * 用户删的，也不是出错了）。重新下载会重新走一遍。 */
#define DL_INSTALLED 7

#define DL_MAX 64
/* Default number of simultaneous downloads, per source. Tunable at runtime via
 * dl_set_limit / the settings endpoint; 3 at once was more than a console
 * wants, so the default is 2 and the user can pick for each page. */
#define DL_DEFAULT_LIMIT 2

/* Multi-connection segmented download for Quark, Baidu and pasted direct links.
 *
 * 0.13.8 goes back to the 0.12.8 shape: 32 MiB ranges over 8 parallel
 * connections, split from 64 MiB up. The brief 4 MiB experiment lowered the
 * per-request size for both drives and multiplied request count; it is reverted
 * here. The range map added after 0.12.8 is kept, because 0.12.8 used the
 * .part's length as the resume point and a preallocated .part made "continue"
 * rename a hollow file as finished.
 *
 * 0.13.12 puts Baidu on the same engine with 4 connections: the probe already
 * proved its CDN honours Range, and one connection only reaches ~8 MB/s on a
 * 100 Mbit line while two files running at once reach the line's ceiling.
 * 0.18.2 起百度的单文件连接数改为页面可调（settings.txt 的 bd_conns=，
 * 默认 8、范围 1–16）：Baidu's speed cap is often per connection, so the
 * number of ranges sharing one signed link is now a user knob. When the CDN
 * refuses a range with 403/412 the attempt mints a fresh link and resumes from
 * the map, and if the whole pool is refused outright the contiguous prefix is
 * collapsed and the download falls back to the single-connection path instead
 * of failing. */
#define SEG_BYTES (32LL * 1024 * 1024)  /* bytes per range */
#define SEG_CONNS 8                     /* quark / direct: connections per file */
#define SEG_CONNS_BD 8                  /* baidu 默认单文件连接数（可调 1–16） */
#define DL_CONNS_MAX 16                 /* 单文件分片连接上限（页面 1–16） */
#define SEG_MIN_BYTES (2 * SEG_BYTES)   /* split only above this */

/* One baidu file at a time. Two files at eight ranges each is 16 concurrent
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

/* 0.30.1：批量入队。begin 之后入队的任务暂不启动，end 时统一按顺序闸门
 * 调度一次；用于一次添加整组文件（分卷压缩包）时避免先入队的卷抢跑。
 * 必须配对调用。 */
void dl_batch_begin(void);
void dl_batch_end(void);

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

/* 0.22.2 待机休眠模式（settings.txt 的 standby=0/1/2，默认 1 自动）；
 * 0.22.3 起自动/永不休眠允许系统自动待机到 500 再保持，不再把主机钉在 1000：
 *   0 关闭：不请求保持；有任务/安装时仍 PowerTick，守卫会暂停非安全盘任务，
 *     待机后按系统默认落 300；
 *   1 自动：安全盘任务/安装进行时不阻止系统自动待机，到 500 后请求保持在
 *     MAIN_ON_STANDBY 直到任务/安装结束；存在 USB 等非安全盘 RUNNING 任务时
 *     仍 PowerTick 保持 1000（否则进 500 会被守卫暂停）；
 *   2 永不休眠：没有任务也不落 300；自动待机到 500（或手动待机）后一直保持
 *     在 500（有 USB 任务时仍 PowerTick 保持 1000）。 */
int dl_standby_mode(void);
int dl_set_standby_mode(int mode);

/* 由电源线程每秒调用：quiet=1 待机/待机准备/刚唤醒宽限期，暂停非安全盘上
 * 的 RUNNING 任务（已交给安装器的除外）并记入恢复名单；quiet=0 且盘已挂好时
 * 自动恢复名单里由待机暂停的任务。只处理自己暂停的，不碰用户手动暂停的。 */
void dl_standby_guard(int quiet);

/* 当前任务数：*safe 安全盘（/data、M.2 原始挂载）上的 RUNNING 任务，*unsafe
 * 非安全盘（USB 等）上的 RUNNING 任务，*waiting 暂停等待用户输入的任务
 * （压缩包密码 need_pwd / 覆盖确认 need_overwrite；0.24.1 起）。safe/unsafe
 * 任一非 0 时电源线程按原策略保活；waiting 非 0 时自动模式也保持 500 在线，
 * 等用户提交输入，避免等待期间主机落 300 断网。 */
void dl_power_running(int *safe, int *unsafe, int *waiting);

/* 0.19.0 百度单文件分片连接数（settings.txt 的 bd_conns=，默认 8、范围 1–16）。
 * 只影响百度任务的 dl_segmented 工作线程数。 */
int dl_bd_conns(void);
int dl_set_bd_conns(int n);

/* 0.31.6 夸克 / 直链单文件分片连接数（settings.txt 的 q_conns= / link_conns=，
 * 默认 8、范围 1–16），与 bd_conns 同规则；三者分别作用于 Drive / 直链 /
 * 百度任务的 dl_segmented 工作线程数。 */
int dl_q_conns(void);
int dl_set_q_conns(int n);
int dl_link_conns(void);
int dl_set_link_conns(int n);

/* 0.22.0 安装方式「自动选择」（settings.txt 的 stream=0/1，默认开；与
 * inst_after 互斥，设 1 时清掉 inst_after，也可与它都不选）：≥ SEG_MIN_BYTES
 * 且支持 Range 的 .pkg/.fpkg 与单卷存储模式压缩包走边下边装，其它压缩包
 * 解压后安装最大 pkg；两项都不选时不自动安装。 */
int dl_stream_enabled(void);
int dl_set_stream(int on);

/* 省空间（0.15.0 起，0.16.0 起默认关，0.24.2 起首次使用默认开，settings.txt
 * 的 trim=0/1，0.22.0 起只决定安装完成后是否删除原文件）：勾选时边下边装的
 * 数据写成分块、PS5 读过即删，安装数据拉完后删除 .pkg / 单卷存储模式压缩包 /
 * 压缩包解出的最大 pkg；未勾选保留原文件。两项安装方式都未选时隐藏且不生效
 * （设置入口清 0）。 */
int dl_stream_trim_enabled(void);
int dl_set_stream_trim(int on);
/* 0.22.0 安装方式「先下后装」（0.16.0，默认关，settings.txt 的 inst_after=0/1；
 * 与 stream 互斥，设 1 时清掉 stream）：.pkg/.fpkg 与单卷存储模式压缩包完整
 * 下载后再安装；其它压缩包解压后安装最大 pkg。 */
int dl_inst_after_enabled(void);
int dl_set_inst_after(int on);

/* 回环源回读已释放的块时调用：按 Range 从网盘现取 [off, off+len) 放进 buf。
 * 成功返回 0、*got 为字节数；失败返回 -1，err 填原因。由 inst.c 在回环
 * 读线程里调用；取数参数（当前直链与请求头）由分片下载开始时快照保存。 */
int dl_trim_refetch(int task_id, long long off, long long len, void *buf,
                    long long *got, char *err, size_t cap);
/* 省空间会话结束/被顶替时清掉下载层保存的取数参数（目录由 inst.c 清理）。 */
void dl_trim_release(int task_id);

/* 0.17.6 压缩包「下载完成后安装」：提交密码或确认覆盖后继续暂停的任务。
 * 密码只保留在进程内存中（不落盘、不写日志，用后清零）；overwrite 为 1
 * 表示用户已确认覆盖解压目录中的同名文件。返回 0，或 -1 且 err 填原因。 */
int dl_archive_secret(int id, const char *password, int overwrite, char *err,
                      size_t cap);

/* Removes finished tasks from the list, restricted to `src` (DL_SRC_ALL drops
 * every source). Returns how many were dropped. */
int dl_clear_finished(int src);

/* 0.14.0：查询一个已完成任务落盘后的最终路径（只认 DL_DONE 且文件仍在、
 * 非空）。成功返回 0，path/name 填好；否则 -1。安装测试用它把任务转成
 * 本机回环 HTTP 源。 */
int dl_task_file(int id, char *path, size_t cap, char *name, size_t ncap);

/* How many are downloading right now. DL_SRC_ALL counts both sources. */
int dl_running(int src);
int dl_count(void);

/* JSON snapshot. Returns 0, or -1 when the buffer is too small. */
int dl_json(char *out, size_t cap);

/* Basename of a URL, sanitised for use as a file name. Always non-empty. */
void dl_guess_name(const char *url, char *out, size_t cap);

void dl_shutdown(void);

#pragma once

#include <stddef.h>

/* 0.14.0 安装调用测试（仅 .pkg / .fpkg）
 *
 * 目的只有一个：验证 pan-dl 进程能不能把下载好的安装包通过本机回环 HTTP
 * 交给 Sony 的安装器（sceAppInstUtilInstallByPackage）。
 *
 * 做法照 ps5upload 实测过的链路：
 *   1. 在 127.0.0.1 上起一个只服务单个 .pkg 的 HTTP 源（GET/HEAD/Range/206/416）；
 *   2. 后台线程里提权并调用 sceAppInstUtilInitialize + InstallByPackage(url)；
 *   3. 调用返回后继续保留 HTTP 源，直到 PS5 把包拉完；
 *   4. 状态通过 /api/install/status 给页面轮询（rc、PS5 请求次数、已发字节）。
 *
 * 本版只服务已经下载完成的文件，不改动任何下载路径。等这一步真机确认后，
 * 下一步才把数据源换成下载中的 .part 做边下边装。 */

/* 文件名是否是 Sony 安装包（.pkg 或 .fpkg，不区分大小写）。 */
int inst_pkg_name(const char *name);

/* 0.24.0：pkg 类型（与 ps5upload pkg_info_kind 同一套分类）。只有 INST_PKG_GAME
 * 是基本游戏本体；PATCH 含补丁/更新包（gp/dp 与 PS5 LIH 增量补丁），DLC 为 ac，
 * APP 为 gde/gda/gdc 等，OTHER 为未知 CATEGORY，UNKNOWN 表示没解析出来。 */
#define INST_PKG_UNKNOWN 0
#define INST_PKG_GAME 1
#define INST_PKG_PATCH 2
#define INST_PKG_DLC 3
#define INST_PKG_APP 4
#define INST_PKG_OTHER 5
const char *inst_pkg_kind_label(int kind);

/* 0.24.0：解析 pkg 判定类型并取 9 位 TITLE_ID。判定方式照 ps5upload
 * payload/src/pkg_info.c 的 pkg_info_read / pkg_info_kind：
 *   - \x7FCNT 容器（PS4 pkg、PS5 普通包）：读条目表（头 0x10 条目数、0x18 偏移，
 *     每项 0x20 字节）找 0x1000 PARAM.SFO，按 CATEGORY 分类（gd=本体、gp/dp=
 *     补丁、ac=DLC、gde/gda/gdc=应用、其它=other）；
 *   - \x7FFIH（PS5 finalized 镜像，0x58 小端 u64 指向内嵌 \x7FCNT）：PARAM.SFO
 *     没写 CATEGORY 时看头部 content_flags(0x78) 的 0x00100000|0x40000000 →
 *     补丁，content_type(0x74) 0x21/0x1B/0x1C → DLC，其余 → 本体；
 *   - \x7FLIH（PS5 增量补丁，0x30 小端 u64 指向 \x7FCNT）：一律补丁。
 * TITLE_ID 优先 PARAM.SFO 的 TITLE_ID，其次 param.json（0x2000 条目）的
 * titleId（0.28.3），没有则取 content_id（0x40 起 36 字节）第一个 '-' 之后到
 * '_' 前的 9 位。
 * rd(ctx, off, buf, len) 按 pkg 坐标随机读取（本地 pkg 传 off=0；压缩包内嵌
 * pkg 由调用方在 ctx 里加压缩包内偏移）；pkg_size 为 pkg 字节数（越界检查）。
 * 成功返回 0 并填 title_id（9 位大写 + NUL，解析不到为空串）、kind（INST_PKG_*）；
 * 不是 pkg、头不完整或读取失败返回 -1，kind 记 INST_PKG_UNKNOWN。 */
typedef int (*inst_pkg_read_fn)(void *ctx, long long off, unsigned char *buf,
                                size_t len);
int inst_pkg_scan(inst_pkg_read_fn rd, void *ctx, long long start_off,
                  long long pkg_size, char title_id[10], int *kind);
/* 从本地文件 path 的 off 偏移处（pkg 起始）解析；pkg_size<=0 表示到文件末尾。 */
int inst_pkg_file_at(const char *path, long long off, long long pkg_size,
                     char title_id[10], int *kind);
/* 主机是否已安装该 TITLE_ID（检查 /user/app/<id> 等目录内是否有 app.json /
 * app.pkg / eboot.bin / sce_sys/param.sfo 等实际文件，仅目录存在不算）。
 * PS5 PKG 安装的游戏目录里是 app.json + app.pkg，不含 eboot.bin / sce_sys。 */
int inst_title_installed(const char *title_id);

/* 开始一次安装调用测试。task_id 只用于页面把状态对应回任务（0 表示无）。
 * 返回 0 已启动；-1 失败，err 里是原因。 */
int inst_start_file(const char *path, const char *name, int task_id, char *err,
                    size_t cap);
/* 一次安装的 PS5 供数是否已完成（供省空间在安装数据拉完后安全删除原文件：
 * 本机 .pkg 安装、压缩包解出的最大 pkg，以及 0.21.0 存储模式压缩包偏移映射
 * 安装）。返回 1 表示 PS5 已把全部包字节拉完并静默期满且无未完成响应；
 * 0 表示还在进行；-1 表示被拒/中止/失败或已被别的安装顶替。 */
int inst_local_pull_done(int task_id);
void inst_local_pull_diag(int task_id, char *out, size_t cap);

/* 0.19.0 待机保活：当前是否有一次还活着的安装（由本 payload 发起、PS5 还在
 * 拉取或安装器尚未返回）。USB 上已交给安装器的任务据此保活到装完。 */
int inst_active(void);
/* 指定任务的安装是否还活着（流式安装/本机安装的 task_id 匹配）。待机守卫
 * 据此跳过暂停：已交给安装器的任务不打断。 */
int inst_task_busy(int task_id);

/* 当前安装测试状态的 JSON（/api/install/status）。返回 0 或 -1（缓冲不够）。 */
int inst_json(char *out, size_t cap);

/* 0.14.1 边下边装：回环 HTTP 源改为读取正在下载的 .part。
 *
 * 下载线程在分片池启动前调 inst_stream_begin：它打开 .part（预分配好的完整
 * 长度）、按已有的分片位图/片内偏移把这些字节标成"可读"，然后起回环源并调
 * InstallByPackage。之后每写完一段就调 inst_stream_mark，等着的读请求会被
 * 唤醒；PS5 请求到还没下载到的位置时，回环线程按 64 KiB 块等待，不伪造数据。
 * 下载完成调 inst_stream_done（所有字节可读，.part 改名后 inode 不变，仍可
 * 通过已打开的 fd 读）；下载暂停/取消/失败调 inst_stream_abort，等待中的
 * 请求立刻失败。
 *
 * 只有 ≥ SEG_MIN_BYTES 的分片下载会走这条路；小文件和不支持 Range 的源
 * 保持"下载完成后再装"的原流程。 */
int inst_stream_begin(int task_id, const char *path, const char *name,
                      long long total, const unsigned char *bits,
                      const long long *part, int n, char *err, size_t cap);
/* 存储（无压缩）单个 RAR 内 pkg 的偏移映射：回环源对 PS5 暴露的仍是
 * [0, total)（total 为 pkg 字节数），底层 pread 实际读
 * base_off + pkg 偏移（指向装着 RAR 的 .part 文件，盘上大小为 file_total）。
 * 就绪位图同样按 pkg 坐标标记，由调用方按映射区间逐个 inst_stream_mark。 */
int inst_stream_begin_at(int task_id, const char *path, const char *name,
                         long long total, long long file_total,
                         long long base_off, const unsigned char *bits,
                         const long long *part, int n, char *err, size_t cap);
void inst_stream_seed(int task_id, const unsigned char *bits,
                      const long long *part, int n);
void inst_stream_mark(int task_id, long long old_pos, long long new_pos);
void inst_stream_done(int task_id);
void inst_stream_abort(int task_id, const char *why);
/* 该任务是否已有活着的流式安装（用于分片重入时不重复调安装器）。 */
int inst_stream_live(int task_id);
/* 该任务是否由流式安装接手（下载完成时跳过再装一次）。 */
int inst_stream_owned(int task_id);

/* 0.14.2：PS5 现在卡在等的最靠前字节偏移；没有等待中的读请求时返回 -1。
 * 分片池领取下一片前先看它：被 PS5 跳读到的片（包尾部元数据等）即使还没
 * 轮到也先下，否则读请求要等到自然轮到，超过 BGFT 的等待上限就报
 * 0x80431068。 */
long long inst_stream_want(int task_id);
/* 该任务本次下载是否已经发起过流式安装且被安装器拒绝（INST_REFUSED）。
 * 百度换链重入时不再重新发起，等下载完由完成路径整包装。 */
int inst_stream_blocked(int task_id);

/* 0.15.0 省空间边下边装：数据不写成一个完整 .part，而是写到 dir/c%05d 的
 * 分块文件里（每块 chunk_bytes，固定 64 MiB）。PS5 读过的块（留一块做回看
 * 缓冲）立即删除，磁盘上"已安装 + 临时分块"最多约等于一个包体大小；头块与
 * 尾块保留到全部读完。PS5 若回头读已删的块，由 dl_trim_refetch 从网盘按
 * Range 现取这一小段，不落盘。返回 0 表示回环源与安装器已发起。
 * keep 非 0（0.15.1 暂停后恢复重发）：不清空分块目录，保留盘上未删分块，
 * 也不拒绝 CALLED 状态的旧会话，直接重新发起一次安装。 */
int inst_stream_begin_trim(int task_id, const char *dir, const char *name,
                           long long total, long long chunk_bytes, int keep,
                           char *err, size_t cap);
/* 0.15.1 暂停恢复：保存/恢复逐出块边界（g_evict_k，表示 1..evict_k-1 块已
 * 从盘上删除）与已释放字节、已交给 PS5 字节计数。 */
int inst_trim_get_state(int task_id, int *evict_k, long long *released,
                        long long *served);
void inst_trim_restore_state(int task_id, int evict_k, long long released,
                             long long served);
/* 删掉一个分块目录（下载层取消/清理任务时用）。 */
void inst_trim_drop(const char *dir);
/* 该任务的省空间会话是否还活着（百度换链重入时不重复发起安装器）。 */
int inst_trim_live(int task_id);
/* 暂停后恢复时能否续用当前会话（额外检查 PS5 是否已断开全部连接超时离开）。 */
int inst_trim_resumable(int task_id);
/* 该任务的分块会话是否已经不能继续（被拒、失败、被别的安装顶替或已中断）。
 * 省空间下载层据此停手并退回普通下载。 */
int inst_stream_dead(int task_id);
/* [off, off+len) 是否已经全部下载完（换链重入时用它恢复分片进度）。 */
int inst_stream_seg_ready(int task_id, long long off, long long len);

/* 退出时停掉回环 HTTP 源。 */
void inst_shutdown(void);

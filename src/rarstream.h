#pragma once

#include <stddef.h>
#include <stdint.h>

#include "httpc.h"

/* RAR5 字典窗口 = 128 KiB << shift；内置 libarchive 已放宽到 2048 MiB
 * （shift 14，WinRAR 7 大文件常用），4096 MiB（shift 15）仍拒绝。 */
#define RAR5_MAX_DICT_SHIFT 14

/* 单个非分卷压缩包（.rar / .zip）内 .pkg/.fpkg 的预检与可选边下边装。
 * 0.20.0 起 dl.c 只使用存储模式 Path A（RAR/ZIP method=0、未加密、非固实：
 * 分片下载 + inst_stream_begin_at 偏移映射随机供数）；0.22.0 起安装方式为
 * 自动选择时单卷存储模式包走边下边装，先下后装时完整下载后按同一偏移映射
 * 直装内嵌 pkg（不解压）；是否删除原压缩包只看省空间。
 * 压缩模式 Path B（rar_stream_run / zip_stream_run 顺序流式解压）已不再接入
 * 下载流程（仅保留库实现与 tools/test-rarstream.c 单测）。 */

#define RAR_SCAN_FOUND 1 /* 找到第一个 .pkg/.fpkg 条目，info 已填好 */
#define RAR_SCAN_MORE 0  /* 这段字节还不够，按 *next_off 继续拉窗口 */
#define RAR_SCAN_NO (-1) /* 不是可用目标：非 RAR / 分卷 / 加密头 / 无 pkg / 头损坏 */

typedef struct {
  long long pkg_size;  /* pkg 解压后字节数 */
  long long pack_size; /* pkg 在 RAR 内占的压缩数据字节数 */
  long long data_off;  /* pkg 数据在 RAR 文件内的绝对起点 */
  int method;          /* 0 = 存储（无压缩），1..5 = 压缩 */
  int solid;           /* 固实压缩标志 */
  int encrypted;       /* pkg 数据加密标志 */
  int split;           /* pkg 跨卷/分片，不是单个完整条目 */
  int unsupported;     /* 条目存在但头特性不被内置解压器支持（如未知解压大小） */
  int dict_shift;      /* RAR5 字典位移：窗口 = 128 KiB << dict_shift，内置解压器上限 2048 MiB(14) */
  int format;          /* 4/5 = RAR4/RAR5，0 = ZIP（ZIP 的 method：0 存储，8 Deflate） */
  int has_crc;         /* 头里是否带有效的 pkg CRC32 */
  int any_encrypted;   /* 0.17.9：本卷扫描中任一文件条目（含非 pkg）带加密标志，用于
                        * 分卷下载前预检密码（仅 rar_split_pick_pkg 填写） */
  uint32_t crc32;      /* pkg 解压后 CRC32（has_crc=1 时有效） */
  long long all_unp_size; /* 0.17.5：全包所有可解出文件解压后大小之和（含最大 pkg），
                           * 仅 rar_pick_pkg 全包扫描填写，用于下载前磁盘峰值检查 */
  char pkg_name[256];  /* 包内 pkg 的纯文件名（去目录、已清洗） */
  char pkg_rel[384];   /* pkg 在包内的安全相对路径（'/' 分隔，保留子目录；用于落盘位置） */
} rar_pkg_info;

/* ZIP 中央目录里的一条条目（0.17.3 全量解压用）：zip_pick_pkg 收集全部
 * 可解析条目并按 data_off 升序返回，流式/本地解压据此顺序落盘全部文件。 */
typedef struct {
  char rel[384];        /* 已清洗安全相对路径（'/' 分隔，无前导 /、无 ..） */
  long long data_off;   /* 压缩数据在 ZIP 文件内的绝对起点 */
  long long pack_size;  /* 压缩数据字节数 */
  long long file_size;  /* 解压后字节数 */
  uint32_t crc32;       /* 中央目录 CRC32 */
  int method;           /* 0 存储 / 8 Deflate */
  int has_crc;
  int encrypted;
  int unsupported;      /* 加密/不支持压缩方式/局部头异常等，解压时跳过 */
  int is_dir;
} zip_arc_entry;
#define ZIP_ARC_MAX_ENTRIES 4096

/* 文件名后缀是否为 .rar / .zip（不区分大小写）。 */
int rar_name_is_rar(const char *name);
int zip_name_is_zip(const char *name);

/* ZIP 头部扫描（含 ZIP64、data descriptor bit 3）：只需一个按绝对偏移读取区间
 * 的回调（HTTP Range 或测试内存读）。找到第一个可用 .pkg/.fpkg 返回
 * RAR_SCAN_FOUND；不可用（非 ZIP / 分卷 / 加密 / 无 pkg / 压缩方式非存储或
 * Deflate）返回 RAR_SCAN_NO 并填 reason。返回 FOUND 时 info->format == 0，
 * method 为 0（存储）或 8（Deflate），solid 恒为 0，CRC32 取自中央目录。 */
typedef int (*zip_range_read_fn)(void *ctx, long long off, size_t len,
                                 unsigned char *dst);
int zip_scan_pkg(zip_range_read_fn rd, void *ctx, long long file_size,
                 rar_pkg_info *info, char *reason, size_t reason_cap);

/* 全包扫描并挑出解压后字节数最大的 .pkg/.fpkg（0.17.3 起「下载完成后安装」
 * 压缩包流程用）。与 zip_scan_pkg 的区别：ZIP 读完整中央目录、RAR 顺序扫完所
 * 有头块；即使最大条目加密/分卷/压缩方式不支持也返回 OK 并置对应标志，让调
 * 用方能区分“没有 pkg”和“有 pkg 但解不了”。返回：
 *   RAR_PICK_OK    找到 pkg，best 已填（检查 encrypted/split/unsupported/method）；
 *   RAR_PICK_NOPKG 确认包内没有 .pkg/.fpkg；
 *   RAR_PICK_ERR   不是支持的单卷压缩包/结构损坏/区间读取失败，reason 填原因。 */
#define RAR_PICK_OK 1
#define RAR_PICK_NOPKG 2
#define RAR_PICK_ERR (-1)
typedef int (*rar_range_read_fn)(void *ctx, long long off, size_t len,
                                 unsigned char *dst);
/* out_entries/out_count 非空时同时返回全部可解析条目（调用方 free(*out_entries）。
 * 条目按 data_off 升序（目录在前），超过 ZIP_ARC_MAX_ENTRIES 视为不支持。 */
int zip_pick_pkg(zip_range_read_fn rd, void *ctx, long long file_size,
                 rar_pkg_info *best, zip_arc_entry **out_entries,
                 int *out_count, char *reason, size_t reason_cap);
/* 0.26.0 分卷 ZIP 下载前加密预检：只读末卷尾部 EOCD 与中央目录（CD 完整落在
 * 末卷内时）判断是否有加密条目。返回 1 已判定（*encrypted 0/1）；0 无法判定
 * （非 ZIP/zip64/CD 跨卷/损坏，reason 说明）；-1 读取失败。 */
int zip_split_tail_encrypted(zip_range_read_fn rd, void *ctx,
                             long long end_vol_size, int *encrypted,
                             char *reason, size_t reason_cap);
int rar_pick_pkg(rar_range_read_fn rd, void *ctx, long long file_size,
                 rar_pkg_info *best, char *reason, size_t reason_cap);

/* 0.17.9 分卷 RAR 单卷下载前预检：与 rar_pick_pkg 相同的窗口扫描，但允许主头
 * 带 VOLUME 标志、允许文件条目跨卷分片（split 置 1 但不再作为错误），并记录
 * 本卷中任何加密条目/加密头。返回 RAR_PICK_OK / RAR_PICK_NOPKG / RAR_PICK_ERR；
 * 加密头/加密文件名等仍返回 RAR_PICK_ERR，reason 含“加密”。 */
int rar_split_pick_pkg(rar_range_read_fn rd, void *ctx, long long file_size,
                       rar_pkg_info *best, char *reason, size_t reason_cap);
/* 0.24.0 分卷组峰值空间预检：扫描单卷的全部文件头，累计“在本卷结束/完整”的
 * 非目录、非加密条目的解压字节数（跨卷条目只计入最后一段，其头里记录的是整
 * 文件解压大小；中间段不重复计入），不要求本卷含 pkg。返回 RAR_PICK_OK 并填
 * best（无 pkg 时 all_unp_size 仍有效、pkg_name 为空）；加密头/结构损坏/读取
 * 失败返回 RAR_PICK_ERR，reason 填原因。 */
int rar_split_scan_volume(rar_range_read_fn rd, void *ctx, long long file_size,
                          rar_pkg_info *best, char *reason,
                          size_t reason_cap);

/* 扫描一段 RAR 字节找第一个 .pkg/.fpkg 条目。
 * fmt_hint：0 表示按 abs_off==0 的魔数自动识别；4/5 表示调用方已在首窗口确认
 * 格式并锁定（跨窗口跳读非零偏移时不会把 RAR5 块误当 RAR4 块猜类型）。
 * abs_off 是 buf 在 RAR 文件中的绝对偏移：abs_off == 0 时先核对魔数；abs_off > 0
 * 时必须等于上一次返回 RAR_SCAN_MORE 给出的 *next_off（块边界）。
 * file_size 为整个 RAR 的文件字节数（用来校验数据区不越界）。
 * 返回 RAR_SCAN_MORE 时 *next_off 严格大于当前位置且 < file_size，可直接作为下
 * 一次 HTTP Range 的起点；返回 RAR_SCAN_NO 时 reason（可 NULL）填原因。 */
int rar_scan_at(const unsigned char *buf, size_t len, long long abs_off,
                long long file_size, rar_pkg_info *info, long long *next_off,
                char *reason, size_t reason_cap, int fmt_hint);

/* ------------------------------------------------------------------ Path B -- */

#define RAR_RUN_OK 0
#define RAR_RUN_NET (-1)       /* 网络传输失败/中断（可由任务层重试） */
#define RAR_RUN_PAUSED (-2)    /* 用户暂停（压缩流不能从条目中间续解） */
#define RAR_RUN_CANCELED (-3)  /* 用户取消 */
#define RAR_RUN_FORMAT (-4)    /* 非 RAR / 包损坏 / 无 pkg / 加密数据 / 大小不符 */
#define RAR_RUN_BEGIN (-5)     /* inst_stream_begin 失败（可退回普通下载） */
#define RAR_RUN_IO (-6)        /* 本地磁盘写入/预分配失败 */

typedef int (*rar_http_fn)(const http_req *req, http_result *out);

typedef struct {
  int (*begin)(int task_id, const char *path, const char *name,
               long long total, char *err, size_t cap);
  void (*mark)(int task_id, long long old_pos, long long new_pos);
  void (*done)(int task_id);
  void (*abort)(int task_id, const char *why);
} rar_inst_hooks;

typedef struct {
  const char *url;
  const char *extra_headers;
  const char *user_agent;
  const char *out_dir;          /* 解压出的 .pkg 保存目录（压缩包所在目录） */
  int method;                   /* 预扫描到的压缩方法号，仅用于日志 */
  long long rar_total;          /* 压缩包文件总字节数（仅用于日志） */
  int has_crc;                  /* 预扫描头里给出的 pkg CRC32 是否可信 */
  uint32_t expected_crc;        /* 期望的 pkg 解压后 CRC32（独立复核） */
  /* 下面 4 项仅 zip_stream_run 使用（RAR 由 rar_stream_run 忽略）：
   * 网络线程只拉 [start_off, start_off + pack_bytes) 这一段 Deflate 压缩数据。 */
  long long start_off;          /* pkg 压缩数据在 ZIP 内的绝对偏移 data_off */
  long long pack_bytes;         /* pkg 压缩数据字节数（>0 走 Range GET） */
  long long pkg_size;           /* pkg 解压后字节数（预分配与完成复核） */
  const char *pkg_name;         /* pkg 纯文件名（已由 zip_scan_pkg 清洗） */
  long long *net_done;          /* 网络已下字节计数（原子写，开始时清零，可 NULL） */
  volatile int *cancel;         /* t->cancel */
  volatile int *pause;          /* t->pause */
  int task_id;
  int read_ms;                  /* HTTP 读超时（0 默认 30000ms） */
  /* 多连接压缩段拉取（可选，0/1 保持原单连接流）：net_conns > 1 且
   * net_fetch_bytes > 0 时，由若干 worker 以 Range 并行拉取
   * [net_fetch_off, net_fetch_off + net_fetch_bytes)，写入临时缓存文件，
   * 网络线程再按连续前缀顺序喂入环形缓冲；解压到目标 pkg 末尾即提前停止并
   * 中止剩余分段请求。临时缓存文件退出前必定删除。 */
  int net_conns;
  long long net_fetch_off;      /* 多连接拉取起始绝对偏移（RAR=0，ZIP=data_off） */
  long long net_fetch_bytes;    /* 多连接拉取总跨度（RAR 可传整包大小配合提前停） */
  /* 0.17.3：只流式解压出 pkg 落盘，不调用安装钩子、不发起 PS5 边下边装。
   * 用于「下载完成后自动安装」压缩包流程：边下载边解压，解完后由下载层删原包
   * 并选最大 pkg 安装。RAR 以 pkg_name 精确匹配目标条目（空=第一个 pkg）。 */
  int extract_only;
  /* 0.17.3 全量解压：extract_only 时把压缩包内所有文件按原相对目录解到
   * out_dir（最大 pkg 仍是安装目标），不再只解出单个 pkg。 */
  int extract_all;
  /* ZIP extract_all：zip_pick_pkg 返回的条目表（按 data_off 升序）。 */
  const zip_arc_entry *zip_entries;
  int zip_entry_count;
  /* 目标最大 pkg 的安全相对路径（为空则回退 pkg_name 裸文件名匹配）。 */
  const char *pkg_rel;
} rar_stream_req;

/* 默认使用真实 http_perform 与 inst.c 流式接口；传入 NULL 的项恢复默认。
 * 只在单元测试中调用。 */
void rar_stream_set_test_hooks(rar_http_fn http_fn,
                               const rar_inst_hooks *inst);

/* 同步顺序解压供数（当前线程解压，内部另起一个网络下载线程 + 16 MiB 环形缓冲）。
 * 成功：解压出的 .pkg 写入 <out_dir>/<包内pkg名>（保留在盘上），RAR 本体不保存，
 *       inst_stream_done 已调用，网络线程已停止并回收，返回 RAR_RUN_OK。
 * 失败/暂停/取消：中止流式安装、停止并回收网络线程、删除临时解压文件，返回负码，
 *       err 填人可读原因。 */
int rar_stream_run(const rar_stream_req *req, char *err, size_t errcap);

/* ZIP Deflate（method=8）顺序流式解压供数：网络线程只 Range 拉取
 * [start_off, start_off + pack_bytes) 的压缩数据，本线程用内嵌 miniz tinfl 流式
 * 解压，复核解压总字节数与 CRC32 后改名为 <out_dir>/<pkg_name> 并保留、不保留
 * ZIP。成功/失败/暂停/取消返回码与 rar_stream_run 完全相同。 */
int zip_stream_run(const rar_stream_req *req, char *err, size_t errcap);

/* ---------------------------------------- 本地完整压缩包解压（0.17.3） -- */

/* “先下载再解压”回退：从已完整落盘的 zip/rar 里挑解压后最大的 .pkg/.fpkg，
 * 解压到 out_dir/<包内 pkg 文件名> 并校验大小/CRC（如有），成功后改名为最终
 * 文件保留。out_name 填纯文件名，out_size 填解压字节数。
 * 返回 RAR_RUN_OK；RAR_RUN_NOPKG 表示包内没有 pkg；其余负码为失败，err 填原因。 */
#define RAR_RUN_NOPKG (-7)
/* 0.17.3：解压压缩包内全部文件到 out_dir（保留安全相对目录结构），同时把解压
 * 后字节数最大的 .pkg/.fpkg 作为安装目标校验大小/CRC；out_name 返回该目标在
 * out_dir 下的相对路径（通常与包内路径一致），out_size 返回其字节数。
 * 其它文件解压失败（不支持方式/路径风险/CRC 错）只跳过不阻断安装目标。 */
int zip_extract_local(const char *archive_path, const char *out_dir, int task_id,
                      char *out_name, size_t name_cap, long long *out_size,
                      char *err, size_t errcap);
int rar_extract_local(const char *archive_path, const char *out_dir, int task_id,
                      char *out_name, size_t name_cap, long long *out_size,
                      char *err, size_t errcap);

/* 0.24.0 内置解压进度回调：dl.c 注册后，zip_extract_local / rar_extract_local
 * 在每处理一个条目时回报 (已处理解压字节, 预计总解压字节)，与 helper 的
 * PROGRESS 事件一起供页面显示“解压中 xx%”。回调在调用线程内同步执行。 */
void rar_set_extract_progress(void (*cb)(int task_id, long long done,
                                         long long total));

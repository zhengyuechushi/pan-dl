/* 0.14.0：安装调用测试（仅 .pkg / .fpkg）
 *
 * 只回答一个问题：pan-dl 这个进程能不能把安装包交给 Sony 的安装器。
 * 做法照 ps5upload 实测可用的链路：
 *
 *   127.0.0.1 回环 HTTP 源（GET/HEAD，支持 Range/206/416）
 *     → 后台线程提权（SYSTEM authid，ps5upload 的 installer 也这么做）
 *     → sceAppInstUtilInitialize()
 *     → sceAppInstUtilInstallByPackage(&meta, &pkg, &playgo)，URI 是回环地址
 *
 * 安装器是异步的：InstallByPackage 返回 0 只代表"接受"，之后 PS5 才按 HTTP
 * Range 把包拉走。所以回环源在调用返回后继续保留，页面通过
 * /api/install/status 看 rc、PS5 请求次数和已发字节，判断安装器有没有真来拉。
 *
 * 本版只服务已经下载完成的文件（dl.c 在任务完成时触发，或页面点按钮），
 * 不改动任何下载路径。真机确认这一步后，再换成服务下载中的 .part 做边下边装。
 *
 * 没有 __SCE__ 的 host 构建不调用 Sony 接口：回环服务与状态机照样能编译，
 * 调 install 时直接报"host 构建不支持"。
 */

#include "inst.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <microhttpd.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "boot.h"
#include "dl.h"
#include "storage.h"

#ifdef __SCE__
#include <ps5/kernel.h>
#endif

#define INST_URL_PATH "/pkg/PanDL_install.pkg"
#define INST_BLOCK (64 * 1024)
#define INST_PATH_MAX 1024
#define INST_NAME_MAX 256
#define INST_LOG_REQS 24
/* 同时卡在等数据上的回环读请求登记表大小（PS5 一般只开一两条连接）。 */
#define INST_WAIT_MAX 8
/* 已接受的安装在最后一次请求之后空闲这么久，才允许新的安装顶替它。 */
#define INST_IDLE_REPLACE 15

enum {
  INST_IDLE = 0,
  INST_STARTING,
  INST_CALLED,
  INST_REFUSED,
  INST_FAILED,
  INST_ABORTED
};

typedef struct {
  int fd;
  long long base;
  long long base_off; /* RAR 存储映射：底层文件内偏移 = base + pos + base_off */
  long long len;
  int stream;   /* 读正在下载的 .part：未就绪的块要等 */
  int gen;      /* 发起时的安装代号，换了一次安装就作废 */
  /* 0.15.0 省空间：读的是分块目录而不是单个 .part */
  int trim;
  int task;
  long long tchunk;
  char tdir[INST_PATH_MAX];
} inst_resp;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_state = INST_IDLE;
static int g_rc;
static int g_has_rc;
static int g_init_rc;
static int g_has_init_rc;
static int g_task_id;
static char g_path[INST_PATH_MAX];
static char g_name[INST_NAME_MAX];
static char g_msg[256];
static char g_url[160];
static long long g_total;
static dev_t g_dev;
static ino_t g_ino;
static int g_requests;
static int g_logged;
static long long g_served;
static time_t g_last_req;
static struct MHD_Daemon *g_mhd;

/* 0.14.1 边下边装。全部受 g_lock 保护；g_scond 用来唤醒等数据的回环线程。
 * g_gen 每次发起安装都加一，旧连接上的 reader 发现代号变了就收尾，不会读
 * 到下一次安装的同名文件。位图按 INST_BLOCK（64 KiB）一块，块完整写入后
 * 置位，读请求只返回已置位的整块，未置位就等。 */
static int g_gen;
static int g_stream_on;
static int g_stream_task;
static int g_stream_fd = -1;
static long long g_stream_total;
static long long g_stream_base_off;
static long long g_stream_nblocks;
static int g_stream_n;
static unsigned char *g_stream_ready;
static int g_stream_finished;
static int g_stream_aborted;
/* 每个等数据的读请求登记自己卡住的绝对偏移（-1 空槽）。分片池用
 * inst_stream_want 取最小值，把 PS5 正在等的那一片提到下一个领取。 */
static long long g_wait_pos[INST_WAIT_MAX] = {-1, -1, -1, -1, -1, -1, -1, -1};
static pthread_cond_t g_scond = PTHREAD_COND_INITIALIZER;

/* 0.15.0 省空间边下边装：数据写在 g_trim_dir/c%05d 的分块文件里（每块
 * g_trim_chunk，64 MiB = 2 个 32 MiB 分片）。PS5 已经读完的块立刻 unlink，
 * 把空间还给磁盘；头块（第 0 块）与尾块（最后一块）钉住到安装结束，因为它们
 * 分别承载包头和包尾元数据。被释放的块如果被回读，就到网盘按 Range 现取
 * 这一小段（不落盘）。全部字节发给 PS5 后，剩下的块与目录一起删掉。
 * 以下变量全部受 g_lock 保护。 */
/* 服务计数粒度：每 256 KiB 一格，记已完整发给 PS5 的字节数。块（64 MiB）
 * 内所有格都满了才算 PS5 读完了这块；用字节计数而不是位图，是为了不要求
 * PS5 的 Range 边界对齐到粒度和跨多次 reader 调用。100 GB 的包约 1.6 MB
 * 内存，换来"哪块能删"这个判断不误删。 */
#define INST_SB (256 * 1024)
static int g_stream_trim;
static char g_trim_dir[INST_PATH_MAX];
static long long g_trim_chunk;
static int g_trim_nchunks;
static unsigned int *g_served_cnt;
static long long g_served_nsb;
static long long g_trim_served_bytes;
static long long g_trim_released;
static int g_evict_k;
static int g_trim_purged;
static int g_trim_refetch_log;
/* 当前未释放的流式响应数（约等于 PS5 还没关闭的 HTTP 拉取连接数）。 */
static int g_open_resp;
/* 本机安装（下载后再装）按 4 KiB 子块去重统计已交给 PS5 的字节数，
 * 以及最后一次真正发出数据的时间。重叠 Range 请求不会再把字节计数
 * 重复累加到包大小以上，HEAD/小探测请求也不会重置数据静默计时。 */
static unsigned char *g_local_bits;
static long long g_local_n4k;
static long long g_local_uniq;
static long long g_last_data;

static const char *
state_name(int state) {
  switch(state) {
    case INST_STARTING: return "starting";
    case INST_CALLED: return "called";
    case INST_REFUSED: return "refused";
    case INST_FAILED: return "failed";
    case INST_ABORTED: return "aborted";
    default: return "idle";
  }
}

static const char *
state_text(int state) {
  switch(state) {
    case INST_STARTING: return "正在调用 InstallByPackage…";
    case INST_CALLED: return "InstallByPackage 已接受，等待 PS5 拉取与安装";
    case INST_REFUSED: return "InstallByPackage 被拒绝";
    case INST_FAILED: return "安装测试启动失败";
    case INST_ABORTED: return "边下边装已中断（下载未完成）";
    default: return "空闲";
  }
}

int
inst_pkg_name(const char *name) {
  const char *base = name ? strrchr(name, '/') : NULL;
  size_t n;

  base = base ? base + 1 : (name ? name : "");
  n = strlen(base);
  if(n > 4 && strcasecmp(base + n - 4, ".pkg") == 0) {
    return 1;
  }
  if(n > 5 && strcasecmp(base + n - 5, ".fpkg") == 0) {
    return 1;
  }
  return 0;
}

/* ------------------------------------- 0.24.0 pkg 类型与 TITLE_ID 解析（ps5upload 同款）
 *
 * 判定方式照 ps5upload payload/src/pkg_info.c 的 pkg_info_read / pkg_info_kind：
 *   - \x7FCNT 容器（PS4 pkg、PS5 普通包）：读条目表找 0x1000 PARAM.SFO，
 *     CATEGORY 即类型（gd=本体、gp/dp=补丁、ac=DLC、gde/gda/gdc=应用…）；
 *   - \x7FFIH 包（PS5 finalized 镜像，0x58 处小端 u64 指向内嵌 \x7FCNT）：
 *     param.json 没有 CATEGORY，改用头部 content_type(0x74)/content_flags(0x78)：
 *     flags 置 0x00100000 或 0x40000000 → 补丁，type 为 0x21/0x1B/0x1C → DLC，
 *     其余 → 本体；
 *   - \x7FLIH 包（PS5 增量补丁，0x30 处小端 u64 指向 \x7FCNT）：一律补丁。
 * TITLE_ID 优先取 PARAM.SFO 的 TITLE_ID；PS5 的 param.json（条目 0x2000）只有
 * titleId/contentId 时从它取；最后取 content_id（0x40 起 36 字节）第一个 '-'
 * 之后到 '_' 前的 9 位。所有偏移都对照 pkg 大小做边界检查。 */
#define INST_PKG_HEAD_LEN 0xA0
#define INST_PKG_MAX_ENTRIES 1024u
#define INST_PKG_MAX_META (256u * 1024u)
#define INST_ENTRY_PARAM_SFO 0x1000u
#define INST_ENTRY_PARAM_JSON 0x2000u
#define INST_PKG_MAGIC_CNT 0x7F434E54u
#define INST_PKG_MAGIC_FIH 0x7F464948u
#define INST_PKG_MAGIC_LIH 0x7F4C4948u

static unsigned short
le16_at(const unsigned char *p) {
  return (unsigned short)((unsigned int)p[0] | ((unsigned int)p[1] << 8));
}

static unsigned int
le32_at(const unsigned char *p) {
  return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
         ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

static unsigned int
be32_at(const unsigned char *p) {
  return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) |
         ((unsigned int)p[2] << 8) | (unsigned int)p[3];
}

static unsigned long long
le64_at(const unsigned char *p) {
  return (unsigned long long)le32_at(p) |
         ((unsigned long long)le32_at(p + 4) << 32);
}

static int
inst_title_id_valid(const char *s) {
  int i;
  int nonzero = 0;

  for(i = 0; i < 9; i++) {
    unsigned char c = (unsigned char)s[i];

    if(c == '0') {
      continue;
    }
    if((c >= 'A' && c <= 'Z') || (c >= '1' && c <= '9')) {
      nonzero = 1;
    } else {
      return 0;
    }
  }
  return nonzero;
}

static int
inst_in_range(long long off, long long len, long long size) {
  return off >= 0 && len >= 0 && size >= 0 && off <= size &&
         len <= size - off;
}

static void
inst_copy_text(char *out, size_t cap, const unsigned char *s, size_t len) {
  size_t n = 0;

  if(!cap) {
    return;
  }
  while(n < len && s[n]) {
    n++;
  }
  while(n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' ||
              s[n - 1] == '\n')) {
    n--;
  }
  if(n >= cap) {
    n = cap - 1;
  }
  memcpy(out, s, n);
  out[n] = 0;
}

static void
inst_title_norm(char tid[10]) {
  int i;

  for(i = 0; i < 9; i++) {
    unsigned char c = (unsigned char)tid[i];

    if(c >= 'a' && c <= 'z') {
      tid[i] = (char)(c - 'a' + 'A');
    }
  }
}

const char *
inst_pkg_kind_label(int kind) {
  switch(kind) {
  case INST_PKG_GAME: return "游戏本体";
  case INST_PKG_PATCH: return "补丁包";
  case INST_PKG_DLC: return "DLC";
  case INST_PKG_APP: return "应用";
  case INST_PKG_OTHER: return "其它";
  default: return "未知";
  }
}

/* PARAM.SFO（\0PSF）：取 CATEGORY 与 TITLE_ID。头 20 字节（keys 表偏移 @8、
 * data 表偏移 @12、条目数 @16），条目每项 16 字节：key 偏移 le16 @0、格式
 * le16 @2、长度 le32 @4、数据偏移 le32 @12。只认字符串格式 0x0004 / 0x0204。 */
static void
inst_parse_sfo(const unsigned char *b, size_t n, char cat[8], char tid[10]) {
  unsigned int keys, data, count, i;

  if(n < 20 || memcmp(b, "\0PSF", 4) != 0) {
    return;
  }
  keys = le32_at(b + 8);
  data = le32_at(b + 12);
  count = le32_at(b + 16);
  if((size_t)keys > n || (size_t)data > n || count > 256) {
    return;
  }
  for(i = 0; i < count; i++) {
    size_t e = 20 + (size_t)i * 16;
    unsigned short fmt, koff;
    unsigned int len, doff;
    size_t kabs, klen, dabs;
    const char *key;

    if(e + 16 > n) {
      break;
    }
    koff = le16_at(b + e);
    fmt = le16_at(b + e + 2);
    len = le32_at(b + e + 4);
    doff = le32_at(b + e + 12);
    kabs = (size_t)keys + koff;
    dabs = (size_t)data + doff;
    if(kabs >= n ||
       !inst_in_range((long long)dabs, (long long)len, (long long)n)) {
      continue;
    }
    key = (const char *)b + kabs;
    klen = strnlen(key, n - kabs);
    if(klen == n - kabs) {
      continue;
    }
    if(fmt != 0x0004 && fmt != 0x0204) {
      continue;
    }
    if(strcmp(key, "CATEGORY") == 0 && !cat[0]) {
      inst_copy_text(cat, 8, b + dabs, len);
    } else if(strcmp(key, "TITLE_ID") == 0 && !tid[0]) {
      inst_copy_text(tid, 10, b + dabs, len);
    }
  }
}

/* 0.28.3：从 param.json（PS5 包的 0x2000 条目）里取一个字符串字段。
 * 最小 JSON 扫描：找 "key" ，跳过空白与冒号，取后面引号内的值（处理 \" 转义）。
 * 找不到返回空串。 */
static void
inst_json_str(const unsigned char *b, size_t n, const char *key, char *out,
              size_t cap) {
  size_t klen = strlen(key);
  size_t i;

  if(!out || !cap) {
    return;
  }
  out[0] = 0;
  for(i = 0; i + klen + 2 < n; i++) {
    size_t j;
    size_t k;

    if(b[i] != '"' || memcmp(b + i + 1, key, klen) != 0 ||
       b[i + 1 + klen] != '"') {
      continue;
    }
    j = i + klen + 2;
    while(j < n && (b[j] == ' ' || b[j] == '\t' || b[j] == '\r' ||
                    b[j] == '\n')) {
      j++;
    }
    if(j >= n || b[j] != ':') {
      i = j;
      continue;
    }
    j++;
    while(j < n && (b[j] == ' ' || b[j] == '\t' || b[j] == '\r' ||
                    b[j] == '\n')) {
      j++;
    }
    if(j >= n || b[j] != '"') {
      i = j;
      continue;
    }
    j++;
    k = 0;
    while(j < n && b[j] != '"' && b[j] != '\0' && k + 1 < cap) {
      if(b[j] == '\\' && j + 1 < n && b[j + 1] != '\0') {
        j++;
      }
      out[k++] = (char)b[j++];
    }
    out[k] = 0;
    return;
  }
}

/* param.json 里 titleId（9 位 TITLE_ID）/ contentId（36 字节 content_id）。
 * 只补空字段；解析不到就不动。 */
static void
inst_parse_param_json(const unsigned char *b, size_t n, char tid[10],
                      char cid[40]) {
  char tmp[48];

  if(!tid[0]) {
    inst_json_str(b, n, "titleId", tmp, sizeof(tmp));
    if(tmp[0]) {
      inst_copy_text(tid, 10, (const unsigned char *)tmp, strlen(tmp));
    }
  }
  if(!cid[0]) {
    inst_json_str(b, n, "contentId", tmp, sizeof(tmp));
    if(tmp[0]) {
      inst_copy_text(cid, 40, (const unsigned char *)tmp, strlen(tmp));
    }
  }
}

/* ps5upload pkg_info_kind：gp/dp→补丁、ac→DLC、gd→本体、gd*→应用、其余 other。 */
static int
inst_cat_kind(const char *cat) {
  char c[8];
  size_t i;

  for(i = 0; i + 1 < sizeof(c) && cat[i]; i++) {
    char ch = cat[i];

    c[i] = (ch >= 'A' && ch <= 'Z') ? (char)(ch - 'A' + 'a') : ch;
  }
  c[i] = 0;
  if(strcmp(c, "gp") == 0 || strcmp(c, "dp") == 0) {
    return INST_PKG_PATCH;
  }
  if(strcmp(c, "ac") == 0) {
    return INST_PKG_DLC;
  }
  if(strcmp(c, "gd") == 0) {
    return INST_PKG_GAME;
  }
  if(c[0] == 'g' && c[1] == 'd') {
    return INST_PKG_APP;
  }
  return INST_PKG_OTHER;
}

int
inst_pkg_scan(inst_pkg_read_fn rd, void *ctx, long long start_off,
              long long pkg_size, char title_id[10], int *kind) {
  unsigned char outer[INST_PKG_HEAD_LEN];
  unsigned char head[INST_PKG_HEAD_LEN];
  unsigned char *table = NULL;
  unsigned char *meta = NULL;
  long long base = 0;
  unsigned int magic, count, table_off;
  unsigned int sfo_off = 0, sfo_len = 0;
  unsigned int js_off = 0, js_len = 0;
  size_t hint;
  int have_sfo = 0;
  int have_js = 0;
  int fih = 0, lih = 0;
  int out_kind = INST_PKG_UNKNOWN;
  char cat[8];
  char tid[10];
  char cid[40];

  if(title_id) {
    title_id[0] = 0;
  }
  if(kind) {
    *kind = INST_PKG_UNKNOWN;
  }
  if(!rd || start_off < 0 || pkg_size < 0x60) {
    return -1;
  }
  memset(outer, 0, sizeof(outer));
  memset(head, 0, sizeof(head));
  memset(cat, 0, sizeof(cat));
  memset(tid, 0, sizeof(tid));
  memset(cid, 0, sizeof(cid));

  hint = pkg_size < INST_PKG_HEAD_LEN ? (size_t)pkg_size : INST_PKG_HEAD_LEN;
  if(rd(ctx, start_off, outer, hint) != 0) {
    return -1;
  }
  magic = be32_at(outer);
  if(magic == INST_PKG_MAGIC_FIH) {
    unsigned long long b;

    if(le16_at(outer + 6) != 3) {
      return -1;
    }
    b = le64_at(outer + 0x58);
    if(b > (unsigned long long)0x7fffffffffffffffLL ||
       !inst_in_range((long long)b, INST_PKG_HEAD_LEN, pkg_size)) {
      return -1;
    }
    base = (long long)b;
    fih = 1;
    if(rd(ctx, start_off + base, head, INST_PKG_HEAD_LEN) != 0) {
      return -1;
    }
  } else if(magic == INST_PKG_MAGIC_LIH) {
    unsigned long long b = le64_at(outer + 0x30);

    if(b > (unsigned long long)0x7fffffffffffffffLL ||
       !inst_in_range((long long)b, INST_PKG_HEAD_LEN, pkg_size)) {
      return -1;
    }
    base = (long long)b;
    lih = 1;
    if(rd(ctx, start_off + base, head, INST_PKG_HEAD_LEN) != 0) {
      return -1;
    }
  } else if(magic == INST_PKG_MAGIC_CNT) {
    if(pkg_size < INST_PKG_HEAD_LEN) {
      return -1;
    }
    memcpy(head, outer, INST_PKG_HEAD_LEN);
  } else {
    return -1;
  }
  if(be32_at(head) != INST_PKG_MAGIC_CNT) {
    return -1;
  }
  inst_copy_text(cid, sizeof(cid), head + 0x40, 36);
  count = be32_at(head + 0x10);
  table_off = be32_at(head + 0x18);
  if(count > 0 && count <= INST_PKG_MAX_ENTRIES &&
     inst_in_range(base + (long long)table_off, (long long)count * 0x20,
                   pkg_size)) {
    table = (unsigned char *)malloc((size_t)count * 0x20);
    if(table &&
       rd(ctx, start_off + base + (long long)table_off, table,
          (size_t)count * 0x20) == 0) {
      unsigned int i;

      for(i = 0; i < count; i++) {
        const unsigned char *e = table + (size_t)i * 0x20;

        if(be32_at(e) == INST_ENTRY_PARAM_SFO && !have_sfo) {
          sfo_off = be32_at(e + 0x10);
          sfo_len = be32_at(e + 0x14);
          have_sfo = 1;
        } else if(be32_at(e) == INST_ENTRY_PARAM_JSON && !have_js) {
          js_off = be32_at(e + 0x10);
          js_len = be32_at(e + 0x14);
          have_js = 1;
        }
      }
    }
    free(table);
  }
  /* 只读 PARAM.SFO（PS4 的 CATEGORY 写在里头）；PS5 的 param.json 没有
   * CATEGORY，类型由 FIH/LIH 头字段判定，不需要读它。 */
  if(have_sfo && sfo_len > 0 && sfo_len <= INST_PKG_MAX_META &&
     inst_in_range(base + (long long)sfo_off, (long long)sfo_len, pkg_size)) {
    meta = (unsigned char *)malloc(sfo_len);
    if(meta &&
       rd(ctx, start_off + base + (long long)sfo_off, meta, sfo_len) == 0) {
      inst_parse_sfo(meta, sfo_len, cat, tid);
    }
    free(meta);
  }
  /* 0.28.3：PS5 包（param.json 在 0x2000 条目）里 TITLE_ID 不一定写进 SFO；
   * SFO 没给出 TITLE_ID（或 SFO 读取失败）时再从 param.json 的 titleId 取。 */
  if(!tid[0] && have_js && js_len > 0 && js_len <= INST_PKG_MAX_META &&
     inst_in_range(base + (long long)js_off, (long long)js_len, pkg_size)) {
    meta = (unsigned char *)malloc(js_len);
    if(meta &&
       rd(ctx, start_off + base + (long long)js_off, meta, js_len) == 0) {
      inst_parse_param_json(meta, js_len, tid, cid);
    }
    free(meta);
  }
  if(lih) {
    out_kind = INST_PKG_PATCH;
  } else {
    if(fih && !cat[0]) {
      unsigned int type = be32_at(head + 0x74);
      unsigned int flags = be32_at(head + 0x78);

      if((flags & 0x00100000u) || (flags & 0x40000000u)) {
        memcpy(cat, "gp", 3);
      } else if(type == 0x21u || type == 0x1Bu || type == 0x1Cu) {
        memcpy(cat, "ac", 3);
      } else {
        memcpy(cat, "gd", 3);
      }
    }
    out_kind = inst_cat_kind(cat);
  }
  /* TITLE_ID：SFO 优先，否则从 content_id 第一个 '-' 之后取到 '_' 前 9 位。 */
  if(!tid[0] && cid[0]) {
    const char *d = strchr(cid, '-');

    if(d) {
      size_t k = 0;

      for(d++; *d && *d != '_' && *d != '-' && k < 9; d++) {
        tid[k++] = *d;
      }
      tid[k] = 0;
      if(k != 9) {
        tid[0] = 0;
      }
    }
  }
  if(tid[0]) {
    inst_title_norm(tid);
    if(strlen(tid) != 9 || !inst_title_id_valid(tid)) {
      tid[0] = 0;
    }
  }
  if(title_id) {
    memcpy(title_id, tid, 10);
  }
  if(kind) {
    *kind = out_kind;
  }
  return 0;
}

static int
inst_fd_read_cb(void *ctx, long long off, unsigned char *buf, size_t len) {
  int fd = *(int *)ctx;
  size_t got = 0;

  while(got < len) {
    ssize_t n = pread(fd, buf + got, len - got,
                      (off_t)(off + (long long)got));

    if(n < 0 && errno == EINTR) {
      continue;
    }
    if(n <= 0) {
      return -1;
    }
    got += (size_t)n;
  }
  return 0;
}

int
inst_pkg_file_at(const char *path, long long off, long long pkg_size,
                 char title_id[10], int *kind) {
  int fd;
  int rc;
  struct stat st;

  if(title_id) {
    title_id[0] = 0;
  }
  if(kind) {
    *kind = INST_PKG_UNKNOWN;
  }
  if(!path || !path[0] || off < 0) {
    return -1;
  }
  fd = open(path, O_RDONLY);
  if(fd < 0) {
    return -1;
  }
  if(fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
    long long avail = (long long)st.st_size - off;

    if(avail <= 0) {
      close(fd);
      return -1;
    }
    if(pkg_size <= 0 || pkg_size > avail) {
      pkg_size = avail;
    }
  } else if(pkg_size <= 0) {
    close(fd);
    return -1;
  }
  rc = inst_pkg_scan(inst_fd_read_cb, &fd, off, pkg_size, title_id, kind);
  close(fd);
  return rc;
}

/* 安装目录里必须真有安装记录/可执行文件才算已安装：只看到空目录（失败安装残留）
 * 不算，避免误跳过。
 * 0.24.0 修复：PS5 用 PKG 安装（sceAppInstUtilInstallByPackage / 系统安装器）的
 * 游戏，/user/app/<TITLE_ID> 里是 app.json + app.pkg（+ app.crc），没有 eboot.bin
 * 也没有 sce_sys/param.json；原来只认 eboot.bin / sce_sys/param.*，导致装好的 PS5
 * 游戏永远判成未安装、重下后仍被拉起安装。singleDPI 的已安装判定同样以
 * /user/app/<TITLE_ID>/app.json 为准。eboot.bin / sce_sys/param.* 保留给 PS4
 * PKG、fPKG 与文件夹/TitleDir 安装（homebrew）形式。 */
static int
inst_app_dir_ready(const char *dir) {
  static const char *marks[] = {
    "app.json", "app.pkg", "eboot.bin", "sce_sys/param.sfo",
    "sce_sys/param.json"
  };
  char p[512];
  struct stat st;
  size_t i;

  for(i = 0; i < sizeof(marks) / sizeof(marks[0]); i++) {
    int n = snprintf(p, sizeof(p), "%s/%s", dir, marks[i]);

    if(n > 0 && (size_t)n < sizeof(p) && stat(p, &st) == 0 &&
       S_ISREG(st.st_mode) && st.st_size > 0) {
      return 1;
    }
  }
  return 0;
}

int
inst_title_installed(const char *title_id) {
  static const char *fmts[] = {
    "/user/app/%s",
    "/mnt/ext0/app/%s",
    "/mnt/ext1/app/%s",
    "/mnt/original_m2/app/%s"
  };
  char path[256];
  char io[256];
  size_t i;

  if(!title_id || !title_id[0] || strlen(title_id) != 9 ||
     !inst_title_id_valid(title_id)) {
    return 0;
  }
  for(i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++) {
    const char *p;
    int n = snprintf(path, sizeof(path), fmts[i], title_id);

    if(n <= 0 || (size_t)n >= sizeof(path)) {
      continue;
    }
    p = storage_io(path, io, sizeof(io));
    if(p && inst_app_dir_ready(p)) {
      return 1;
    }
  }
  return 0;
}

/* ------------------------------------------- 0.14.1 边下边装：就绪位图 */

/* 0.15.0：拼一个分块文件路径 "<dir>/c00000"。 */
static int
trim_chunk_path(const char *dir, int k, char *out, size_t cap) {
  int n;

  if(!dir || !dir[0]) {
    return -1;
  }
  n = snprintf(out, cap, "%s/c%05d", dir, k);
  return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

/* 删掉分块目录里的全部文件，再删目录本身。目录归本次流式安装独占，里面只
 * 有 c%05d 文件，所以不需要递归。失败（比如已经删过或根本不存在）不报。 */
static void
inst_trim_purge_dir(const char *dir) {
  DIR *d;
  struct dirent *de;
  char p[INST_PATH_MAX + 64];
  char iobuf[INST_PATH_MAX];

  if(!dir || !dir[0]) {
    return;
  }
  dir = storage_io(dir, iobuf, sizeof(iobuf));
  d = opendir(dir);
  if(d) {
    while((de = readdir(d)) != NULL) {
      if(!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
        continue;
      }
      if(snprintf(p, sizeof(p), "%s/%s", dir, de->d_name) > 0 &&
         strlen(p) < sizeof(p)) {
        unlink(p);
      }
    }
    closedir(d);
  }
  rmdir(dir);
}

/* 该块（[k*chunk, (k+1)*chunk)）的所有 64 KiB 块是否都已下载完。调用方持有
 * g_lock。块大小是 INST_BLOCK 的整数倍，所以只需按 INST_BLOCK 边界查。 */
static int
trim_chunk_ready_locked(int k) {
  long long start;
  long long end;
  long long b;
  long long b0;
  long long b1;

  if(!g_stream_ready || g_trim_chunk <= 0) {
    return 0;
  }
  start = (long long)k * g_trim_chunk;
  end = start + g_trim_chunk;
  if(end > g_stream_total) {
    end = g_stream_total;
  }
  if(start < 0 || start >= end) {
    return 0;
  }
  b0 = start / INST_BLOCK;
  b1 = (end + INST_BLOCK - 1) / INST_BLOCK;
  for(b = b0; b < b1 && b < g_stream_nblocks; b++) {
    /* 只把整块落在本块范围内的 64 KiB 块算在内：最后一块文件可能不满
     * 64 KiB，它的就绪位在整段（到文件末尾）写完时才置位，正好对应本块
     * 的末尾。 */
    long long be = (b + 1) * (long long)INST_BLOCK;

    if(be > g_stream_total) {
      be = g_stream_total;
    }
    if(be > end) {
      break;
    }
    if(!(g_stream_ready[b >> 3] & (1u << (b & 7)))) {
      return 0;
    }
  }
  return 1;
}

/* 记下 [start, start+len) 已经发给 PS5（按 INST_SB 累加，格子封顶为该格
 * 的实际字节数）。重复读同一段会让计数提前满，最坏的结果是多删一块、之后
 * 走网盘现取，不会把没下载到的数据发出去。调用方持有 g_lock。 */
static void
trim_mark_served_locked(long long start, long long len) {
  if(!g_stream_trim || !g_served_cnt || len <= 0 || start < 0) {
    return;
  }
  while(len > 0) {
    long long sb = start / INST_SB;
    long long sb_start = sb * INST_SB;
    long long sb_end = sb_start + INST_SB;
    long long seg_end = start + len;
    unsigned int cap;
    unsigned int add;

    if(sb < 0 || sb >= g_served_nsb) {
      break;
    }
    if(sb_end > g_stream_total) {
      sb_end = g_stream_total;
    }
    if(seg_end > sb_end) {
      seg_end = sb_end;
    }
    if(seg_end <= start) {
      break;
    }
    cap = (unsigned int)(sb_end - sb_start);
    add = (unsigned int)(seg_end - start);
    if(g_served_cnt[sb] < cap) {
      unsigned int was = g_served_cnt[sb];
      unsigned int now = was + add;

      if(now > cap) {
        now = cap;
      }
      g_served_cnt[sb] = now;
      g_trim_served_bytes += (long long)(now - was);
    }
    len -= (long long)(seg_end - start);
    start = seg_end;
  }
}

/* 第 k 块的全部字节是否都发给过 PS5。调用方持有 g_lock。 */
static int
trim_chunk_served_locked(int k) {
  long long start;
  long long end;
  long long sb;
  long long sb0;
  long long sb1;

  if(!g_stream_trim || !g_served_cnt || g_trim_chunk <= 0) {
    return 0;
  }
  start = (long long)k * g_trim_chunk;
  end = start + g_trim_chunk;
  if(end > g_stream_total) {
    end = g_stream_total;
  }
  if(start < 0 || start >= end) {
    return 0;
  }
  sb0 = start / INST_SB;
  sb1 = (end + INST_SB - 1) / INST_SB;
  for(sb = sb0; sb < sb1 && sb < g_served_nsb; sb++) {
    long long sstart = sb * INST_SB;
    long long send = sstart + INST_SB;
    unsigned int cap;

    if(send > g_stream_total) {
      send = g_stream_total;
    }
    cap = (unsigned int)(send - sstart);
    if(g_served_cnt[sb] < cap) {
      return 0;
    }
  }
  return 1;
}

/* 把已经整块下载完、且 PS5 已经读完的块文件删掉（第 0 块与最后一块钉住
 * 不动）。删的时候保留一块的回看余量：第 k+1 块也读完了才删第 k 块，PS5
 * 重试刚才那个 Range 时还能直接读到文件，不必走网盘现取。调用方持有
 * g_lock。 */
static void
trim_evict_locked(void) {
  if(!g_stream_trim || g_trim_chunk <= 0 || g_trim_nchunks <= 0) {
    return;
  }
  if(g_evict_k < 1) {
    g_evict_k = 1;
  }
  while(g_evict_k < g_trim_nchunks - 1) {
    int k = g_evict_k;
    long long kend = (long long)(k + 1) * g_trim_chunk;
    char path[INST_PATH_MAX + 64];

    if(kend > g_stream_total) {
      kend = g_stream_total;
    }
    if(!trim_chunk_ready_locked(k)) {
      break;
    }
    if(!trim_chunk_served_locked(k)) {
      break;
    }
    /* 回看余量：下一块（最后一块钉住时除外）也读完了才删这一块。 */
    if(k + 1 < g_trim_nchunks - 1 && !trim_chunk_served_locked(k + 1)) {
      break;
    }
    if(trim_chunk_path(g_trim_dir, k, path, sizeof(path)) != 0) {
      break;
    }
    unlink(path);
    g_trim_released += kend - (long long)k * g_trim_chunk;
    g_evict_k++;
    /* 100 GB 的文件有 1600 块，不能每块一条日志；前几块各打一条方便确认
     * 机制在工作，之后每 16 块（1 GiB）一条。 */
    if(g_evict_k <= 5 || (g_evict_k & 15) == 0) {
      boot_trace("边下边装（省空间）: 已释放第 %d 块，累计释放 %lld MiB",
                 k, g_trim_released >> 20);
    }
  }
}

static void
local_bits_free_locked(void) {
  free(g_local_bits);
  g_local_bits = NULL;
  g_local_n4k = 0;
  g_local_uniq = 0;
}

static void
local_mark_served_locked(long long off, long long len) {
  long long total = g_total;
  long long end = off + len;
  long long first = (off + 4095) / 4096;
  long long last_excl = end / 4096;
  long long i;

  if(total <= 0 || g_local_n4k <= 0 || off >= total || len <= 0) {
    return;
  }
  if(end > total) {
    end = total;
    last_excl = end / 4096;
  }
  if(total % 4096 != 0 && end >= total) {
    if(last_excl < (total / 4096) + 1) {
      last_excl = (total / 4096) + 1;
    }
  }
  if(last_excl > g_local_n4k) {
    last_excl = g_local_n4k;
  }
  for(i = first; i < last_excl; i++) {
    unsigned char mask = (unsigned char)(1u << (i & 7));

    if(!(g_local_bits[i >> 3] & mask)) {
      long long b = i * 4096;
      long long sz = (b + 4096 <= total) ? 4096 : (total - b);

      g_local_bits[i >> 3] |= mask;
      g_local_uniq += sz > 0 ? sz : 0;
    }
  }
}

/* 释放当前流式安装的 fd 与位图。调用方持有 g_lock。keep_dir 非 0 时保留省
 * 空间分块目录（暂停后原安装已死、要重发安装但接着用盘上未删分块）。 */
static void
stream_reset_locked(int keep_dir) {
  int i;

  if(g_stream_trim && g_trim_dir[0] && !keep_dir) {
    /* 省空间模式：分块目录里没读完的块一并删掉，下载层保存的取数参数也
     * 清掉（目录已经不存在了）。 */
    inst_trim_purge_dir(g_trim_dir);
  }
  if(g_stream_on && g_stream_task > 0) {
    dl_trim_release(g_stream_task);
  }
  g_stream_trim = 0;
  g_trim_dir[0] = 0;
  g_trim_chunk = 0;
  g_trim_nchunks = 0;
  free(g_served_cnt);
  g_served_cnt = NULL;
  g_served_nsb = 0;
  g_trim_served_bytes = 0;
  g_trim_released = 0;
  g_evict_k = 0;
  g_trim_purged = 0;
  g_trim_refetch_log = 0;
  g_last_data = 0;
  local_bits_free_locked();
  g_open_resp = 0;
  if(g_stream_fd >= 0) {
    close(g_stream_fd);
    g_stream_fd = -1;
  }
  free(g_stream_ready);
  g_stream_ready = NULL;
  g_stream_on = 0;
  g_stream_task = 0;
  g_stream_total = 0;
  g_stream_base_off = 0;
  g_stream_nblocks = 0;
  g_stream_n = 0;
  g_stream_finished = 0;
  g_stream_aborted = 0;
  for(i = 0; i < INST_WAIT_MAX; i++) {
    g_wait_pos[i] = -1;
  }
}

/* 读请求卡住时登记/注销自己的偏移。登记表满了就不登记（按需优先只是
 * 加速，不登记也不会出错）。调用方持有 g_lock。 */
static void
wait_add_locked(long long pos) {
  int i;

  for(i = 0; i < INST_WAIT_MAX; i++) {
    if(g_wait_pos[i] < 0) {
      g_wait_pos[i] = pos;
      return;
    }
  }
}

static void
wait_del_locked(long long pos) {
  int i;

  for(i = 0; i < INST_WAIT_MAX; i++) {
    if(g_wait_pos[i] == pos) {
      g_wait_pos[i] = -1;
      return;
    }
  }
}

/* 把 [old_pos, new_pos) 之间已经完整写入的 64 KiB 块置位并唤醒读者。
 * old_pos 是同一片内上一次写到的位置，字节是连续往后的；第一次调用时它
 * 可能是片内 part[] 偏移（块前缀已由 stream_seed_locked 标记），所以从
 * old_pos 所在块开始检查即可，不必回到片起点。调用方持有 g_lock。 */
static void
stream_mark_locked(long long old_pos, long long new_pos) {
  long long b;
  int changed = 0;

  if(!g_stream_ready || g_stream_total <= 0 || new_pos <= old_pos) {
    return;
  }
  if(old_pos < 0) {
    old_pos = 0;
  }
  if(new_pos > g_stream_total) {
    new_pos = g_stream_total;
  }
  if(old_pos >= new_pos) {
    return;
  }
  for(b = old_pos / INST_BLOCK; b < g_stream_nblocks; b++) {
    long long end = (b + 1) * (long long)INST_BLOCK;

    if(end > g_stream_total) {
      end = g_stream_total;
    }
    if(new_pos < end) {
      break;
    }
    if(!(g_stream_ready[b >> 3] & (1u << (b & 7)))) {
      g_stream_ready[b >> 3] |= (unsigned char)(1u << (b & 7));
      changed = 1;
    }
  }
  if(changed) {
    pthread_cond_broadcast(&g_scond);
  }
}

/* 用下载层已有的分片位图/片内偏移初始化就绪位图：这样续传（.part 里已有
 * 部分字节）时，PS5 能立刻读到上次已经下好的部分。调用方持有 g_lock。 */
static void
stream_seed_locked(const unsigned char *bits, const long long *part, int n) {
  int i;

  if(!g_stream_ready || g_stream_total <= 0) {
    return;
  }
  for(i = 0; i < n && i < g_stream_n; i++) {
    long long start = (long long)i * SEG_BYTES;
    long long end = start + SEG_BYTES;
    long long pos = start;

    if(end > g_stream_total) {
      end = g_stream_total;
    }
    if(bits && (bits[i >> 3] & (1u << (i & 7)))) {
      pos = end;
    } else if(part && part[i] > 0) {
      pos = start + part[i];
      if(pos > end) {
        pos = end;
      }
    }
    if(pos > start) {
      stream_mark_locked(start, pos);
    }
  }
}

void
inst_stream_seed(int task_id, const unsigned char *bits, const long long *part,
                 int n) {
  if(task_id <= 0) {
    return;
  }
  pthread_mutex_lock(&g_lock);
  if(g_stream_on && g_stream_task == task_id && !g_stream_aborted &&
     !g_stream_finished) {
    stream_seed_locked(bits, part, n);
  }
  pthread_mutex_unlock(&g_lock);
}

void
inst_stream_mark(int task_id, long long old_pos, long long new_pos) {
  if(task_id <= 0) {
    return;
  }
  pthread_mutex_lock(&g_lock);
  if(g_stream_on && g_stream_task == task_id && !g_stream_aborted &&
     !g_stream_finished) {
    stream_mark_locked(old_pos, new_pos);
  }
  pthread_mutex_unlock(&g_lock);
}

void
inst_stream_done(int task_id) {
  pthread_mutex_lock(&g_lock);
  if(g_stream_on && g_stream_task == task_id && !g_stream_aborted) {
    g_stream_finished = 1;
    if(g_state == INST_STARTING || g_state == INST_CALLED) {
      snprintf(g_msg, sizeof(g_msg), "下载已全部完成，继续等待 PS5 拉取安装");
    }
    pthread_cond_broadcast(&g_scond);
  }
  pthread_mutex_unlock(&g_lock);
}

void
inst_stream_abort(int task_id, const char *why) {
  char pdir[INST_PATH_MAX];
  int had_trim = 0;
  int had_task = 0;

  pdir[0] = 0;
  pthread_mutex_lock(&g_lock);
  if(g_stream_on && g_stream_task == task_id && !g_stream_aborted) {
    g_stream_aborted = 1;
    g_stream_finished = 0;
    if(g_state == INST_STARTING || g_state == INST_CALLED) {
      g_state = INST_ABORTED;
      snprintf(g_msg, sizeof(g_msg), "边下边装已中断：%s",
               why ? why : "下载未完成");
    }
    /* 省空间模式：分块已经删了一部分，剩下的不能当续传数据用，直接清掉。 */
    if(g_stream_trim && g_trim_dir[0]) {
      snprintf(pdir, sizeof(pdir), "%s", g_trim_dir);
      had_trim = 1;
    }
    had_task = g_stream_task;
    pthread_cond_broadcast(&g_scond);
  }
  pthread_mutex_unlock(&g_lock);
  if(had_trim) {
    inst_trim_purge_dir(pdir);
  }
  if(had_task > 0) {
    dl_trim_release(had_task);
  }
}

int
inst_stream_live(int task_id) {
  int r;

  pthread_mutex_lock(&g_lock);
  r = task_id > 0 && g_stream_on && g_stream_task == task_id &&
      !g_stream_aborted && !g_stream_finished &&
      (g_state == INST_STARTING || g_state == INST_CALLED);
  pthread_mutex_unlock(&g_lock);
  return r;
}

int
inst_stream_owned(int task_id) {
  int r;

  pthread_mutex_lock(&g_lock);
  r = task_id > 0 && g_stream_on && g_stream_task == task_id &&
      !g_stream_aborted &&
      (g_stream_finished || g_state == INST_STARTING ||
       g_state == INST_CALLED);
  pthread_mutex_unlock(&g_lock);
  return r;
}

long long
inst_stream_want(int task_id) {
  long long best = -1;
  int i;

  pthread_mutex_lock(&g_lock);
  if(task_id > 0 && g_stream_on && g_stream_task == task_id &&
     !g_stream_aborted && !g_stream_finished) {
    for(i = 0; i < INST_WAIT_MAX; i++) {
      if(g_wait_pos[i] >= 0 && (best < 0 || g_wait_pos[i] < best)) {
        best = g_wait_pos[i];
      }
    }
  }
  pthread_mutex_unlock(&g_lock);
  return best;
}

int
inst_stream_blocked(int task_id) {
  int r;

  pthread_mutex_lock(&g_lock);
  r = task_id > 0 && g_stream_on && g_stream_task == task_id &&
      g_state == INST_REFUSED;
  pthread_mutex_unlock(&g_lock);
  return r;
}

int
inst_trim_live(int task_id) {
  int r;

  pthread_mutex_lock(&g_lock);
  r = task_id > 0 && g_stream_on && g_stream_task == task_id &&
      g_stream_trim && !g_stream_aborted &&
      (g_state == INST_STARTING || g_state == INST_CALLED);
  pthread_mutex_unlock(&g_lock);
  return r;
}

/* 暂停后恢复时判断会话能不能续：除 inst_trim_live 的条件外，若 PS5 已把
 * 所有拉取连接关掉且超过 10 秒没来要数据（典型是 BGFT 120 秒超时放弃），
 * 视为不可续，让调用方重发安装而不是干等。 */
int
inst_trim_resumable(int task_id) {
  int r;

  pthread_mutex_lock(&g_lock);
  r = task_id > 0 && g_stream_on && g_stream_task == task_id &&
      g_stream_trim && !g_stream_aborted &&
      (g_state == INST_STARTING || g_state == INST_CALLED);
  if(r && g_state == INST_CALLED && g_open_resp == 0 && g_requests > 0 &&
     time(NULL) - g_last_req > 10) {
    r = 0;
  }
  pthread_mutex_unlock(&g_lock);
  return r;
}

/* 暂停时保存、恢复时读回的逐出与计数状态（都受 g_lock 保护）。 */
int
inst_trim_get_state(int task_id, int *evict_k, long long *released,
                    long long *served) {
  int ok = 0;

  pthread_mutex_lock(&g_lock);
  if(task_id > 0 && g_stream_on && g_stream_task == task_id &&
     g_stream_trim && !g_stream_aborted) {
    if(evict_k) {
      *evict_k = g_evict_k > 1 ? g_evict_k : 1;
    }
    if(released) {
      *released = g_trim_released;
    }
    if(served) {
      *served = g_trim_served_bytes;
    }
    ok = 1;
  }
  pthread_mutex_unlock(&g_lock);
  return ok;
}

void
inst_trim_restore_state(int task_id, int evict_k, long long released,
                        long long served) {
  pthread_mutex_lock(&g_lock);
  if(task_id > 0 && g_stream_on && g_stream_task == task_id &&
     g_stream_trim && !g_stream_aborted) {
    if(evict_k < 1) {
      evict_k = 1;
    }
    if(evict_k > g_trim_nchunks) {
      evict_k = g_trim_nchunks;
    }
    g_evict_k = evict_k;
    g_trim_released = released > 0 ? released : 0;
    g_trim_served_bytes = served > 0 ? served : 0;
    if(g_trim_served_bytes > g_stream_total) {
      g_trim_served_bytes = g_stream_total;
    }
    g_trim_purged = (g_stream_total > 0 && g_trim_served_bytes >= g_stream_total)
                      ? 1 : 0;
  }
  pthread_mutex_unlock(&g_lock);
}

int
inst_stream_seg_ready(int task_id, long long off, long long len) {
  long long b;
  long long b0;
  long long b1;
  int r = 0;

  if(task_id <= 0 || off < 0 || len <= 0) {
    return 0;
  }
  pthread_mutex_lock(&g_lock);
  if(g_stream_on && g_stream_task == task_id && g_stream_trim &&
     !g_stream_aborted && g_stream_ready && g_stream_total > 0) {
    if(off + len > g_stream_total) {
      len = g_stream_total - off;
    }
    b0 = off / INST_BLOCK;
    b1 = (off + len + INST_BLOCK - 1) / INST_BLOCK;
    if(off + len <= g_stream_total) {
      r = 1;
      for(b = b0; b < b1 && b < g_stream_nblocks; b++) {
        if(!(g_stream_ready[b >> 3] & (1u << (b & 7)))) {
          r = 0;
          break;
        }
      }
    }
  }
  pthread_mutex_unlock(&g_lock);
  return r;
}

void
inst_trim_drop(const char *dir) {
  char iobuf[INST_PATH_MAX];

  if(!dir || !dir[0]) {
    return;
  }
  dir = storage_io(dir, iobuf, sizeof(iobuf));
  /* 目录被外部删掉（取消/退回普通下载/重启清理），若它正属于一个还活着
   * 的省空间会话，必须让该会话立刻停手：否则 PS5 继续拉、回环源只能去
   * 网盘回读这些已删的块。取消的语义就是彻底放弃。 */
  pthread_mutex_lock(&g_lock);
  if(g_stream_trim && g_stream_on && g_trim_dir[0] &&
     strcmp(g_trim_dir, dir) == 0 && !g_stream_aborted) {
    g_stream_aborted = 1;
    g_stream_finished = 0;
    if(g_state == INST_STARTING || g_state == INST_CALLED) {
      g_state = INST_ABORTED;
      snprintf(g_msg, sizeof(g_msg), "省空间边下边装的临时数据已清理");
    }
    pthread_cond_broadcast(&g_scond);
  }
  pthread_mutex_unlock(&g_lock);
  inst_trim_purge_dir(dir);
}

int
inst_stream_dead(int task_id) {
  int r;

  if(task_id <= 0) {
    return 1;
  }
  pthread_mutex_lock(&g_lock);
  /* 会话已经不在了（被别的安装顶替、退出、重置），或者已经中止/被拒/失败：
   * 省空间模式下的下载不能再等 PS5 来读。 */
  r = !(g_stream_on && g_stream_task == task_id) || g_stream_aborted ||
      g_state == INST_REFUSED || g_state == INST_FAILED ||
      g_state == INST_ABORTED;
  pthread_mutex_unlock(&g_lock);
  return r;
}

/* --------------------------------------------- 回环 HTTP 源（Range/206） */

static int
pick_loopback_port(void) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a;
  socklen_t alen = sizeof(a);
  unsigned short port = 0;

  if(fd < 0) {
    return 0;
  }
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = 0;
  if(bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0 &&
     getsockname(fd, (struct sockaddr *)&a, &alen) == 0) {
    port = ntohs(a.sin_port);
  }
  close(fd);
  return (int)port;
}

/* 1 = 满足的单个范围；0 = 没有 Range 或格式不认识（按整文件 200 处理）；
 * -1 = 范围越界（416）。只支持单段 bytes=，多段按 200 处理。 */
static int
parse_range(const char *h, long long total, long long *out_start,
            long long *out_end) {
  const char *p;
  char *endp = NULL;
  long long a, b;

  if(!h || strncmp(h, "bytes=", 6) != 0 || strchr(h, ',')) {
    return 0;
  }
  p = h + 6;
  while(*p == ' ') {
    p++;
  }
  if(*p == '-') {
    /* bytes=-N：最后 N 字节 */
    a = strtoll(p + 1, &endp, 10);
    if(endp == p + 1 || a <= 0) {
      return 0;
    }
    if(a > total) {
      a = total;
    }
    *out_start = total - a;
    *out_end = total - 1;
    return 1;
  }
  a = strtoll(p, &endp, 10);
  if(endp == p || *endp != '-') {
    return 0;
  }
  p = endp + 1;
  if(*p == 0 || *p == ' ' || *p == '\r' || *p == '\n') {
    b = total - 1;
  } else {
    b = strtoll(p, &endp, 10);
    if(endp == p) {
      return 0;
    }
  }
  if(a < 0 || a >= total) {
    return -1;
  }
  if(b < a) {
    return -1;
  }
  if(b >= total) {
    b = total - 1;
  }
  *out_start = a;
  *out_end = b;
  return 1;
}

static ssize_t
inst_reader(void *cls, uint64_t pos, char *buf, size_t max) {
  inst_resp *r = (inst_resp *)cls;
  size_t want;
  ssize_t n;
  off_t at;
  long long abs_at;
  char purge_dir[INST_PATH_MAX];
  long long purge_rel = 0;

  purge_dir[0] = 0;
  if(!r || (r->fd < 0 && !r->trim)) {
    return MHD_CONTENT_READER_END_OF_STREAM;
  }
  if(pos >= (uint64_t)r->len) {
    return MHD_CONTENT_READER_END_OF_STREAM;
  }
  want = max;
  if((long long)(pos + want) > r->len) {
    want = (size_t)(r->len - (long long)pos);
  }
  if(want == 0) {
    return MHD_CONTENT_READER_END_OF_STREAM;
  }
  at = (off_t)(r->base + (long long)pos + r->base_off);
  abs_at = r->base + (long long)pos;
  if(r->stream) {
    /* 边下边装：只发已经下载到的整块。没有就绪字节就等下载线程唤醒，
     * 每 200ms 醒一次看是否已被中止。返回短读是合法的：MHD 会带着新的
     * pos 再调一次，这样数据到达多少就能发多少。等待期间登记自己卡住的
     * 偏移，分片池据此把 PS5 正在等的片提前领取。 */
    long long at_abs = abs_at;
    long long wantn = (long long)want;

    pthread_mutex_lock(&g_lock);
    wait_add_locked(at_abs);
    pthread_mutex_unlock(&g_lock);
    for(;;) {
      long long avail = 0;

      pthread_mutex_lock(&g_lock);
      if(r->gen != g_gen || g_stream_aborted) {
        wait_del_locked(at_abs);
        pthread_mutex_unlock(&g_lock);
        return MHD_CONTENT_READER_END_WITH_ERROR;
      }
      if(g_stream_finished) {
        avail = wantn;
      } else {
        long long p = at_abs;
        long long limit = at_abs + wantn;

        while(p < limit) {
          long long blk = p / INST_BLOCK;
          long long be;

          if(blk >= g_stream_nblocks ||
             !(g_stream_ready[blk >> 3] & (1u << (blk & 7)))) {
            break;
          }
          be = (blk + 1) * (long long)INST_BLOCK;
          if(be > g_stream_total) {
            be = g_stream_total;
          }
          p = be < limit ? be : limit;
        }
        avail = p - at_abs;
      }
      if(avail > 0) {
        wait_del_locked(at_abs);
        pthread_mutex_unlock(&g_lock);
        want = (size_t)avail;
        break;
      }
      {
        struct timeval tv;
        struct timespec ts;

        gettimeofday(&tv, NULL);
        ts.tv_sec = tv.tv_sec;
        ts.tv_nsec = tv.tv_usec * 1000L + 200L * 1000L * 1000L;
        if(ts.tv_nsec >= 1000000000L) {
          ts.tv_sec++;
          ts.tv_nsec -= 1000000000L;
        }
        (void)pthread_cond_timedwait(&g_scond, &g_lock, &ts);
      }
      pthread_mutex_unlock(&g_lock);
    }
  }
  if(r->trim) {
    /* 省空间：数据在分块文件里，一次只读一个块文件、读完即关（不长期持有
     * fd，否则已 unlink 的块要等 fd 关掉才真正释放空间）。请求可能跨块
     * 边界（Range 起点不是 64 MiB 对齐时），所以按块拆开读。 */
    long long ch = r->tchunk;
    long long cur = abs_at;
    size_t remaining = want;
    ssize_t got = 0;

    if(ch <= 0) {
      return MHD_CONTENT_READER_END_WITH_ERROR;
    }
    while(remaining > 0) {
      char cpath[INST_PATH_MAX + 64];
      int k = (int)(cur / ch);
      long long coff = cur % ch;
      size_t take = remaining;
      int cfd;

      if((long long)take > ch - coff) {
        take = (size_t)(ch - coff);
      }
      if(trim_chunk_path(r->tdir, k, cpath, sizeof(cpath)) != 0) {
        break;
      }
      cfd = open(cpath, O_RDONLY);
      if(cfd < 0) {
        break;
      }
      n = pread(cfd, buf + got, take, (off_t)coff);
      close(cfd);
      if(n <= 0) {
        break;
      }
      got += n;
      cur += n;
      remaining -= (size_t)n;
      if((size_t)n < take) {
        break;
      }
    }
    if(got > 0) {
      n = got;
    } else {
      /* 块文件已经被释放（或此刻不在磁盘上）：按 Range 从网盘现取这一小段，
       * 直接交给 MHD 的缓冲区，不落盘。只有 PS5 回头读旧位置才会走到这里。 */
      char ferr[160];
      long long gotn = 0;
      int logged = 0;
      int k = ch > 0 ? (int)(abs_at / ch) : 0;

      ferr[0] = 0;
      if(dl_trim_refetch(r->task, abs_at, (long long)want, buf, &gotn, ferr,
                         sizeof(ferr)) == 0 && gotn > 0) {
        n = (ssize_t)gotn;
        pthread_mutex_lock(&g_lock);
        if(g_trim_refetch_log < 8) {
          g_trim_refetch_log++;
          logged = 1;
        }
        pthread_mutex_unlock(&g_lock);
        if(logged) {
          boot_trace("边下边装（省空间）: PS5 回读已释放的第 %d 块（偏移 %lld），"
                     "已从网盘现取 %lld 字节",
                     k, abs_at, gotn);
        }
      } else {
        boot_trace("边下边装（省空间）: PS5 回读偏移 %lld 失败：%s", abs_at,
                   ferr[0] ? ferr : "块文件不在且无法重取");
        return MHD_CONTENT_READER_END_WITH_ERROR;
      }
    }
  } else {
    n = pread(r->fd, buf, want, at);
  }
  if(n < 0) {
    return MHD_CONTENT_READER_END_WITH_ERROR;
  }
  if(n == 0) {
    return MHD_CONTENT_READER_END_OF_STREAM;
  }
  pthread_mutex_lock(&g_lock);
  g_served += n;
  g_last_req = time(NULL);
  g_last_data = time(NULL);
  if(g_local_bits && !r->trim) {
    local_mark_served_locked(abs_at, (long long)n);
  }
  if(r->trim && r->gen == g_gen && !g_stream_aborted) {
    trim_mark_served_locked(abs_at, (long long)n);
    trim_evict_locked();
    if(!g_trim_purged && g_stream_total > 0 &&
       g_trim_served_bytes >= g_stream_total) {
      g_trim_purged = 1;
      purge_rel = g_trim_released;
      if(g_trim_dir[0]) {
        snprintf(purge_dir, sizeof(purge_dir), "%s", g_trim_dir);
      }
    }
  }
  pthread_mutex_unlock(&g_lock);
  if(purge_dir[0]) {
    /* 全部字节已经交给 PS5：钉住的头块、尾块和目录也一起删。取数参数先
     * 留着（dl_trim_release 在下一次会话开始/退出时调），万一 PS5 还回头
     * 读一小段，还能从网盘现取。 */
    boot_trace("边下边装（省空间）: 全部 %lld 字节已交给 PS5，删除剩余临时分块"
               "（已释放 %lld MiB）",
               (long long)(g_trim_served_bytes > 0 ? g_trim_served_bytes : 0),
               purge_rel >> 20);
    inst_trim_purge_dir(purge_dir);
  }
  return n;
}

static void
inst_resp_free(void *cls) {
  inst_resp *r = (inst_resp *)cls;

  if(!r) {
    return;
  }
  pthread_mutex_lock(&g_lock);
  if(g_open_resp > 0) {
    g_open_resp--;
  }
  pthread_mutex_unlock(&g_lock);
  if(r->fd >= 0) {
    close(r->fd);
  }
  free(r);
}

static enum MHD_Result
inst_simple(struct MHD_Connection *conn, unsigned int status,
            const char *body) {
  struct MHD_Response *resp;
  enum MHD_Result ret;

  resp = MHD_create_response_from_buffer(strlen(body), (void *)body,
                                         MHD_RESPMEM_PERSISTENT);
  if(!resp) {
    return MHD_NO;
  }
  MHD_add_response_header(resp, MHD_HTTP_HEADER_CONTENT_TYPE,
                          "text/plain; charset=utf-8");
  ret = MHD_queue_response(conn, status, resp);
  MHD_destroy_response(resp);
  return ret;
}

static enum MHD_Result
inst_http(void *cls, struct MHD_Connection *conn, const char *url,
          const char *method, const char *version, const char *upload_data,
          size_t *upload_data_size, void **con_cls) {
  static int marker;
  char path[INST_PATH_MAX];
  long long total;
  dev_t dev;
  ino_t ino;
  int active;
  int streaming = 0;
  int trim = 0;
  int rtask = 0;
  long long tchunk = 0;
  char tdir[INST_PATH_MAX];
  int gen = 0;
  int is_get, is_head;
  int do_log = 0;
  int seq = 0;
  const char *range_val;
  char range_desc[96];
  long long start = 0, end = -1;
  long long base_off = 0;
  int rr = 0;
  unsigned int status = MHD_HTTP_OK;
  struct stat st;
  int fd = -1;
  inst_resp *rc = NULL;
  struct MHD_Response *resp = NULL;
  enum MHD_Result ret = MHD_NO;
  char hdr[128];

  (void)cls;
  (void)version;
  (void)upload_data;

  /* MHD 的两段调用：第一段只建上下文，第二段 upload_data_size 为 0 才回。 */
  if(!*con_cls) {
    *con_cls = &marker;
    return MHD_YES;
  }
  if(*upload_data_size) {
    *upload_data_size = 0;
    return MHD_YES;
  }

  is_get = !strcmp(method, MHD_HTTP_METHOD_GET);
  is_head = !strcmp(method, MHD_HTTP_METHOD_HEAD);
  if(!is_get && !is_head) {
    return inst_simple(conn, MHD_HTTP_METHOD_NOT_ALLOWED,
                       "method not allowed");
  }

  tdir[0] = 0;
  pthread_mutex_lock(&g_lock);
  active = (g_state == INST_STARTING || g_state == INST_CALLED) && g_path[0];
  snprintf(path, sizeof(path), "%s", g_path);
  total = g_total;
  dev = g_dev;
  ino = g_ino;
  gen = g_gen;
  streaming = active && g_stream_on && g_stream_task == g_task_id &&
              (g_stream_fd >= 0 || g_stream_trim);
  if(streaming) {
    base_off = g_stream_base_off;
  }
  if(streaming && g_stream_trim) {
    trim = 1;
    rtask = g_task_id;
    tchunk = g_trim_chunk;
    snprintf(tdir, sizeof(tdir), "%s", g_trim_dir);
  }
  g_requests++;
  g_last_req = time(NULL);
  seq = g_requests;
  if(g_logged < INST_LOG_REQS) {
    g_logged++;
    do_log = 1;
  }
  pthread_mutex_unlock(&g_lock);

  range_val = MHD_lookup_connection_value(conn, MHD_HEADER_KIND,
                                          MHD_HTTP_HEADER_RANGE);
  snprintf(range_desc, sizeof(range_desc), "%s", range_val ? range_val : "-");
  if(strlen(range_desc) > 80) {
    range_desc[80] = 0;
  }

  if(!active || strcmp(url, INST_URL_PATH) != 0) {
    status = MHD_HTTP_NOT_FOUND;
    ret = inst_simple(conn, status, "not found");
    goto logged;
  }

  /* 打开文件并核对身份：安装开始后被删/被换掉的文件不再以旧名字发出去。
   * 边下边装时用的是发起时打开的 .part fd（dup 一份给本请求），这样下载
   * 完成改名、甚至取消 unlink 之后，已经开始的请求仍读到同一个 inode。 */
  if(streaming) {
    if(trim) {
      /* 省空间：没有单个 fd 可查，文件按请求现开（见 inst_reader）。 */
      if(!tdir[0]) {
        status = MHD_HTTP_NOT_FOUND;
        ret = inst_simple(conn, status, "package gone");
        goto logged;
      }
    } else {
      pthread_mutex_lock(&g_lock);
      if(g_stream_fd >= 0 && g_gen == gen) {
        fd = dup(g_stream_fd);
      }
      pthread_mutex_unlock(&g_lock);
      if(fd < 0) {
        status = MHD_HTTP_NOT_FOUND;
        ret = inst_simple(conn, status, "package gone");
        goto logged;
      }
    }
  } else {
    fd = open(path, O_RDONLY);
    if(fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
       st.st_dev != dev || st.st_ino != ino || (long long)st.st_size != total) {
      status = MHD_HTTP_NOT_FOUND;
      if(fd >= 0) {
        close(fd);
        fd = -1;
      }
      ret = inst_simple(conn, status, "package gone");
      goto logged;
    }
  }

  rr = parse_range(range_val, total, &start, &end);
  if(rr < 0) {
    status = MHD_HTTP_RANGE_NOT_SATISFIABLE;
    resp = MHD_create_response_from_buffer(0, (void *)"", MHD_RESPMEM_PERSISTENT);
    if(resp) {
      snprintf(hdr, sizeof(hdr), "bytes */%lld", total);
      MHD_add_response_header(resp, MHD_HTTP_HEADER_CONTENT_RANGE, hdr);
      ret = MHD_queue_response(conn, status, resp);
      MHD_destroy_response(resp);
    } else {
      ret = MHD_NO;
    }
    close(fd);
    goto logged;
  }
  if(rr == 0) {
    start = 0;
    end = total - 1;
    status = MHD_HTTP_OK;
  } else {
    status = MHD_HTTP_PARTIAL_CONTENT;
  }

  rc = calloc(1, sizeof(*rc));
  if(!rc) {
    close(fd);
    return MHD_NO;
  }
  rc->fd = fd;
  rc->base = start;
  rc->base_off = base_off;
  rc->len = end - start + 1;
  rc->stream = streaming;
  rc->gen = gen;
  rc->trim = trim;
  rc->task = rtask;
  rc->tchunk = tchunk;
  if(trim) {
    snprintf(rc->tdir, sizeof(rc->tdir), "%s", tdir);
  }
  pthread_mutex_lock(&g_lock);
  g_open_resp++;
  pthread_mutex_unlock(&g_lock);
  resp = MHD_create_response_from_callback((uint64_t)rc->len, INST_BLOCK,
                                           &inst_reader, rc, &inst_resp_free);
  if(!resp) {
    inst_resp_free(rc);
    return MHD_NO;
  }
  /* 所有权已交给 response，成功或失败都由 inst_resp_free 关 fd。 */
  rc = NULL;
  fd = -1;

  MHD_add_response_header(resp, MHD_HTTP_HEADER_CONTENT_TYPE,
                          "application/octet-stream");
  MHD_add_response_header(resp, MHD_HTTP_HEADER_ACCEPT_RANGES, "bytes");
  MHD_add_response_header(resp, MHD_HTTP_HEADER_LAST_MODIFIED,
                          "Thu, 01 Jan 2026 00:00:00 GMT");
  if(status == MHD_HTTP_PARTIAL_CONTENT) {
    snprintf(hdr, sizeof(hdr), "bytes %lld-%lld/%lld", start, end, total);
    MHD_add_response_header(resp, MHD_HTTP_HEADER_CONTENT_RANGE, hdr);
  }
  ret = MHD_queue_response(conn, status, resp);
  MHD_destroy_response(resp);

logged:
  if(do_log) {
    boot_trace("安装测试回环 #%d: %s %s Range=%s -> %u", seq, method, url,
               range_desc, status);
  }
  return ret;
}

/* ------------------------------------------------ Sony 安装器调用（PS5） */

#ifdef __SCE__
/* 与 ps5upload payload/include/sceAppInstUtil.h 的 ABI 一致。MetaInfo 尾巴
 * 那 8 字节 Sony 会读：栈上残留的非零值会让它把普通安装当补丁路径，返回
 * 0x80B2116F（对方在 FW 13.60 上实测过）。这里整体 memset 清零。 */
typedef struct {
  const char *uri;
  const char *ex_uri;
  const char *playgo_scenario_id;
  const char *content_id;
  const char *content_name;
  const char *icon_url;
  uint64_t unknown_30;
  uint64_t reserved[7];
} inst_meta_info;

typedef struct {
  char content_id[0x30];
  int content_type;
  int content_platform;
} inst_pkg_info;

typedef struct {
  char languages[30][8];
  char playgo_scenario_ids[64][3];
  char content_ids[64][0x30];
  unsigned char unknown[6480];
} inst_playgo_info;

_Static_assert(sizeof(inst_meta_info) == 0x70, "MetaInfo must be 0x70");

extern int sceAppInstUtilInitialize(void);
extern int sceAppInstUtilInstallByPackage(inst_meta_info *meta,
                                          inst_pkg_info *pkg_info,
                                          inst_playgo_info *playgo);

/* ps5upload installer 的 inst_escalate_self：SYSTEM authid + uid 0 + 根目录。
 * 不改的话 InstallByPackage 在部分固件上会直接拒绝 URL（0x80B22404）或在
 * Initialize 的 BGFT 门禁上失败。任何一步失败都只记日志继续，不阻断测试。 */
static int
inst_escalate(void) {
  pid_t pid = getpid();
  intptr_t root;
  uint8_t caps[16];
  uint8_t attrs[32];
  int err = 0;

  if(kernel_set_ucred_uid(pid, 0) != 0) err |= 1;
  if(kernel_set_ucred_ruid(pid, 0) != 0) err |= 2;
  if(kernel_set_ucred_svuid(pid, 0) != 0) err |= 4;
  if(kernel_set_ucred_rgid(pid, 0) != 0) err |= 8;
  if(kernel_set_ucred_svgid(pid, 0) != 0) err |= 16;
  root = kernel_get_root_vnode();
  if(root) {
    if(kernel_set_proc_rootdir(pid, root) != 0) err |= 32;
    if(kernel_set_proc_jaildir(pid, root) != 0) err |= 64;
  }
  if(kernel_set_ucred_authid(pid, 0x4801000000000013ULL) != 0) err |= 128;
  memset(caps, 0xff, sizeof(caps));
  if(kernel_set_ucred_caps(pid, caps) != 0) err |= 256;
  memset(attrs, 0, sizeof(attrs));
  attrs[0] = 0x80;
  if(kernel_set_ucred_attrs(pid, attrs) != 0) err |= 512;
  return err;
}

static int
inst_call_sony(const char *url, const char *name) {
  /* static：Sony 可能在调用返回后继续读这些指针指向的字符串。 */
  static inst_meta_info meta;
  static inst_pkg_info pkg;
  static inst_playgo_info playgo;
  static char card_name[INST_NAME_MAX];
  static char card_url[sizeof(g_url)];
  int rc;

  memset(&meta, 0, sizeof(meta));
  memset(&pkg, 0, sizeof(pkg));
  memset(&playgo, 0, sizeof(playgo));
  snprintf(card_name, sizeof(card_name), "%s", name ? name : "Pan-DL");
  snprintf(card_url, sizeof(card_url), "%s", url ? url : "");
  meta.uri = card_url;
  meta.ex_uri = "";
  meta.playgo_scenario_id = "";
  meta.content_id = "";
  meta.content_name = card_name;
  meta.icon_url = "";
  rc = sceAppInstUtilInstallByPackage(&meta, &pkg, &playgo);
  return rc;
}
#endif

#ifdef __SCE__
static const char *
inst_hint(unsigned int code) {
  switch(code) {
    case 0x80A30002u: return "（空间不足）";
    case 0x80A30004u:
    case 0x80A3000Au: return "（缺少本体，先装基础游戏）";
    case 0x80A30008u:
    case 0x80A30009u: return "（包损坏或类型不对）";
    case 0x80A3000Cu: return "（游戏正在运行，先关掉）";
    case 0x80A3000Du: return "（固件版本不够）";
    case 0x80A3000Fu: return "（补丁与本体不匹配）";
    case 0x80A30011u: return "（本体版本不对）";
    case 0x80A30017u: return "（DLC 需要先装本体）";
    case 0x80A30019u: return "（补丁包无效或损坏）";
    case 0x80B22404u: return "（安装器拒绝该 URL：权限或网络预检）";
    case 0x80B21106u: return "（安装器拒绝该 URI 形式）";
    case 0x80B2116Fu: return "（安装器拒绝该包元数据）";
    /* PS5 拉不到数据（等回环源超时/连接被断）时 InstallByPackage 会等
     * 120 秒再返回这个码。边下边装时就是它要读的位置迟迟没下到。 */
    case 0x80431064u:
    case 0x80431068u: return "（PS5 拉取安装包数据超时或中断）";
    default: return "";
  }
}
#endif

static void *
inst_call_thread(void *arg) {
  char url[sizeof(g_url)];
  char name[INST_NAME_MAX];

  (void)arg;
  pthread_mutex_lock(&g_lock);
  snprintf(url, sizeof(url), "%s", g_url);
  snprintf(name, sizeof(name), "%s", g_name);
  pthread_mutex_unlock(&g_lock);

#ifndef __SCE__
  (void)url;
  (void)name;
  pthread_mutex_lock(&g_lock);
  g_state = INST_FAILED;
  snprintf(g_msg, sizeof(g_msg), "host 构建不调用 Sony 安装器");
  pthread_mutex_unlock(&g_lock);
  boot_trace("安装测试: host 构建，跳过 Sony 调用");
  return NULL;
#else
  int init_rc = 0;
  int rc = 0;
  {
    pid_t me = getpid();
    uint64_t auth = kernel_get_ucred_authid(me);
    int esc = -1;

    boot_trace("安装测试: 进程 uid=%d euid=%d authid=0x%llX", (int)getuid(),
               (int)geteuid(), (unsigned long long)auth);
    if(auth != 0x4801000000000013ULL) {
      esc = inst_escalate();
      boot_trace("安装测试: 提权 err=0x%x，authid 现在 0x%llX", esc,
                 (unsigned long long)kernel_get_ucred_authid(me));
    } else {
      boot_trace("安装测试: 已有安装权限 authid，跳过提权");
    }
  }

  init_rc = sceAppInstUtilInitialize();
  boot_trace("安装测试: sceAppInstUtilInitialize -> 0x%08X",
             (unsigned)init_rc);

  boot_trace("安装测试: 调用 sceAppInstUtilInstallByPackage，URI %s", url);
  rc = inst_call_sony(url, name);
  boot_trace("安装测试: sceAppInstUtilInstallByPackage -> 0x%08X%s", (unsigned)rc,
             rc == 0 ? "" : inst_hint((unsigned)rc));

  {
    struct MHD_Daemon *stop = NULL;
    unsigned int ucode = (unsigned)rc;
    char pdir[INST_PATH_MAX];
    int rel_task = 0;

    pdir[0] = 0;
    pthread_mutex_lock(&g_lock);
    g_init_rc = init_rc;
    g_has_init_rc = 1;
    g_rc = rc;
    g_has_rc = 1;
    if(rc == 0) {
      if(g_state == INST_ABORTED || g_stream_aborted) {
        g_state = INST_ABORTED;
        snprintf(g_msg, sizeof(g_msg),
                 "InstallByPackage 已接受，但边下边装已中断");
      } else {
        g_state = INST_CALLED;
        snprintf(g_msg, sizeof(g_msg),
                 "InstallByPackage 已接受（rc=0），等待 PS5 拉取与安装");
      }
    } else {
      g_state = INST_REFUSED;
      snprintf(g_msg, sizeof(g_msg), "InstallByPackage 被拒：0x%08X%s", ucode,
               inst_hint(ucode));
      /* 被拒就没人会来拉，回环源可以停了；还在等数据的回环线程也要醒。 */
      if(g_stream_on && g_stream_task == g_task_id) {
        g_stream_aborted = 1;
        g_stream_finished = 0;
        if(g_stream_trim && g_trim_dir[0]) {
          snprintf(pdir, sizeof(pdir), "%s", g_trim_dir);
        }
        rel_task = g_stream_task;
        pthread_cond_broadcast(&g_scond);
      }
      stop = g_mhd;
      g_mhd = NULL;
    }
    pthread_mutex_unlock(&g_lock);
    if(pdir[0]) {
      inst_trim_purge_dir(pdir);
    }
    if(rel_task > 0) {
      dl_trim_release(rel_task);
    }
    if(stop) {
      MHD_stop_daemon(stop);
    }
  }
  return NULL;
#endif
}

/* 起一个只绑 127.0.0.1 的回环 HTTP 服务；返回 daemon 与端口。
 *
 * 0.14.2：每连接一个线程（MHD_USE_THREAD_PER_CONNECTION）。边下边装的读
 * 请求会卡在还没下载到的块上，单线程事件循环里卡住一个就整个服务停住，
 * PS5 再开新连接或并行读别的范围全都没人应。每个连接各自一个线程后，
 * 谁等数据只卡谁，已就绪的数据随时能发出去。 */
static struct MHD_Daemon *
inst_daemon_start(unsigned short *out_port) {
  struct MHD_Daemon *mhd = NULL;
  struct sockaddr_in addr;
  unsigned short port = 0;
  int tries;

  for(tries = 0; tries < 4 && !mhd; tries++) {
    int p = pick_loopback_port();

    if(p <= 0) {
      continue;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((unsigned short)p);
    mhd = MHD_start_daemon(MHD_USE_INTERNAL_POLLING_THREAD | MHD_USE_ITC |
                               MHD_USE_THREAD_PER_CONNECTION,
                           p, NULL, NULL, &inst_http, NULL,
                           MHD_OPTION_SOCK_ADDR, &addr,
                           MHD_OPTION_CONNECTION_TIMEOUT, (unsigned int)300,
                           MHD_OPTION_END);
    if(mhd) {
      port = (unsigned short)p;
    }
  }
  *out_port = port;
  return mhd;
}

static int
inst_spawn_call(void) {
  pthread_t th;
  pthread_attr_t attr;
  int started = -1;

  if(pthread_attr_init(&attr) == 0) {
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256u * 1024u);
    started = pthread_create(&th, &attr, inst_call_thread, NULL);
    pthread_attr_destroy(&attr);
  } else {
    started = pthread_create(&th, NULL, inst_call_thread, NULL);
    if(started == 0) {
      pthread_detach(th);
    }
  }
  return started == 0 ? 0 : -1;
}

/* 0.14.1 边下边装：和 inst_start_file 走同一条 Sony 调用链，区别只是回环源
 * 读的是正在写入的 .part，并用就绪位图决定哪些字节可以发。`bits`/`part`/`n`
 * 是下载层已经载入的分片位图与片内偏移（续传时用来预置就绪块），可以全为
 * NULL。返回 0：回环源已起、安装器调用线程已发起；-1：没能起来，err 填原因。 */
int
inst_stream_begin(int task_id, const char *path, const char *name, long long total,
                  const unsigned char *bits, const long long *part, int n,
                  char *err, size_t cap) {
  return inst_stream_begin_at(task_id, path, name, total, total, 0, bits, part, n,
                              err, cap);
}

int
inst_stream_begin_at(int task_id, const char *path, const char *name,
                     long long total, long long file_total, long long base_off,
                     const unsigned char *bits, const long long *part, int n,
                     char *err, size_t cap) {
  struct stat st;
  struct MHD_Daemon *old = NULL;
  struct MHD_Daemon *mhd = NULL;
  unsigned short port = 0;
  unsigned char *ready = NULL;
  long long nblocks;
  int sfd = -1;
  char iobuf[INST_PATH_MAX];

  if(err && cap) {
    err[0] = 0;
  }
  if(path && path[0]) {
    path = storage_io(path, iobuf, sizeof(iobuf));
  }
  if(task_id <= 0 || !path || !path[0] || !name || !name[0] || total <= 0 ||
     file_total < total || base_off < 0 || base_off > file_total - total) {
    snprintf(err, cap, "边下边装参数无效");
    return -1;
  }
  if(!inst_pkg_name(name)) {
    snprintf(err, cap, "只支持 .pkg / .fpkg");
    return -1;
  }
  nblocks = (total + INST_BLOCK - 1) / INST_BLOCK;
  if(nblocks > (64LL << 20)) {
    snprintf(err, cap, "文件过大，不支持边下边装");
    return -1;
  }
  sfd = open(path, O_RDONLY);
  if(sfd < 0 || fstat(sfd, &st) != 0 || !S_ISREG(st.st_mode) ||
     (long long)st.st_size != file_total) {
    if(sfd >= 0) {
      close(sfd);
    }
    snprintf(err, cap, "数据文件不可读或大小不符（应为 %lld 字节）", file_total);
    return -1;
  }
  ready = (unsigned char *)calloc((size_t)((nblocks + 7) / 8), 1);
  if(!ready) {
    close(sfd);
    snprintf(err, cap, "内存不足");
    return -1;
  }

  pthread_mutex_lock(&g_lock);
  if(g_state == INST_STARTING) {
    pthread_mutex_unlock(&g_lock);
    close(sfd);
    free(ready);
    snprintf(err, cap, "上一次 InstallByPackage 调用还没返回");
    return -1;
  }
  if(g_state == INST_CALLED) {
    time_t now = time(NULL);

    if(g_requests == 0 || now - g_last_req < INST_IDLE_REPLACE) {
      pthread_mutex_unlock(&g_lock);
      close(sfd);
      free(ready);
      snprintf(err, cap, "上一次安装仍在进行（PS5 还在拉取），稍后再试");
      return -1;
    }
  }
  if(g_stream_on) {
    stream_reset_locked(0);
  }
  /* 0.21.0：偏移映射安装（存储压缩包）要能像本机文件安装一样判定 PS5 是否
   * 已把整个 pkg 拉完（省空间安装完成后删原压缩包），这里按 pkg 坐标分配
   * 4 KiB 已发位图；回环源读数据时用相对 pkg 的 abs_at 标记。 */
  local_bits_free_locked();
  old = g_mhd;
  g_mhd = NULL;
  g_gen++;
  g_state = INST_STARTING;
  g_rc = 0;
  g_has_rc = 0;
  g_init_rc = 0;
  g_has_init_rc = 0;
  g_task_id = task_id;
  g_total = total;
  {
    long long n4k = (total + 4095) / 4096;
    size_t nb;

    if(n4k > 0 && n4k <= 268435456LL) {
      nb = (size_t)(n4k / 8 + (n4k % 8 ? 1 : 0));
      g_local_bits = (unsigned char *)calloc(nb, 1);
      if(g_local_bits) {
        g_local_n4k = n4k;
      }
    }
  }
  g_dev = st.st_dev;
  g_ino = st.st_ino;
  g_requests = 0;
  g_logged = 0;
  g_served = 0;
  g_last_req = time(NULL);
  g_url[0] = 0;
  snprintf(g_path, sizeof(g_path), "%s", path);
  snprintf(g_name, sizeof(g_name), "%s", name);
  snprintf(g_msg, sizeof(g_msg), "正在启动边下边装…");
  g_stream_on = 1;
  g_stream_task = task_id;
  g_stream_fd = sfd;
  g_stream_total = total;
  g_stream_base_off = base_off;
  g_stream_nblocks = nblocks;
  g_stream_n = n;
  g_stream_ready = ready;
  g_stream_finished = 0;
  g_stream_aborted = 0;
  stream_seed_locked(bits, part, n);
  pthread_mutex_unlock(&g_lock);

  if(old) {
    MHD_stop_daemon(old);
  }
  mhd = inst_daemon_start(&port);
  if(!mhd) {
    pthread_mutex_lock(&g_lock);
    g_state = INST_FAILED;
    stream_reset_locked(0);
    pthread_cond_broadcast(&g_scond);
    snprintf(g_msg, sizeof(g_msg), "回环 HTTP 源起不来: %s", strerror(errno));
    pthread_mutex_unlock(&g_lock);
    snprintf(err, cap, "回环 HTTP 源起不来: %s", strerror(errno));
    return -1;
  }

  pthread_mutex_lock(&g_lock);
  g_mhd = mhd;
  snprintf(g_url, sizeof(g_url), "http://127.0.0.1:%u%s", (unsigned)port,
           INST_URL_PATH);
  snprintf(g_msg, sizeof(g_msg), "回环源已就绪，正在调用 InstallByPackage…");
  pthread_mutex_unlock(&g_lock);
  if(base_off > 0) {
    boot_trace("边下边装（RAR 存储映射）: 包内 %s → 回环源 %s，pkg %lld 字节"
               "映射到 RAR 文件偏移 %lld 起", name, g_url, total, base_off);
  } else {
    boot_trace("边下边装: %s → 回环源 %s，%lld 字节（%d 片，已预置就绪块）",
               name, g_url, total, n > 0 ? n : (int)nblocks);
  }

  if(inst_spawn_call() != 0) {
    struct MHD_Daemon *stop = NULL;

    pthread_mutex_lock(&g_lock);
    stop = g_mhd;
    g_mhd = NULL;
    g_state = INST_FAILED;
    stream_reset_locked(0);
    pthread_cond_broadcast(&g_scond);
    snprintf(g_msg, sizeof(g_msg), "无法创建安装线程");
    pthread_mutex_unlock(&g_lock);
    if(stop) {
      MHD_stop_daemon(stop);
    }
    snprintf(err, cap, "无法创建安装线程");
    return -1;
  }
  return 0;
}

/* 0.15.0 省空间边下边装：和 inst_stream_begin 同一条 Sony 调用链，区别是
 * 数据源不是单个 .part，而是 dir 下的分块文件（下载层按 chunk_bytes 一块
 * 写入，回环源按需打开并 pread，PS5 读完的块由下载层之外的本模块 unlink）。
 * 省空间会话总是从头开始，没有已有数据可预置。返回 0 已发起，-1 失败。 */
int
inst_stream_begin_trim(int task_id, const char *dir, const char *name,
                       long long total, long long chunk_bytes, int keep,
                       char *err, size_t cap) {
  struct stat st;
  struct MHD_Daemon *old = NULL;
  struct MHD_Daemon *mhd = NULL;
  unsigned short port = 0;
  unsigned char *ready = NULL;
  unsigned int *scnt = NULL;
  long long nblocks;
  long long nsb;
  int nchunks;
  char iobuf[INST_PATH_MAX];

  if(err && cap) {
    err[0] = 0;
  }
  if(dir && dir[0]) {
    dir = storage_io(dir, iobuf, sizeof(iobuf));
  }
  if(task_id <= 0 || !dir || !dir[0] || !name || !name[0] || total <= 0 ||
     chunk_bytes <= 0 || chunk_bytes % INST_BLOCK != 0) {
    snprintf(err, cap, "省空间边下边装参数无效");
    return -1;
  }
  if(!inst_pkg_name(name)) {
    snprintf(err, cap, "只支持 .pkg / .fpkg");
    return -1;
  }
  if(stat(dir, &st) == 0 && !S_ISDIR(st.st_mode)) {
    snprintf(err, cap, "分块路径不是目录");
    return -1;
  }
  nblocks = (total + INST_BLOCK - 1) / INST_BLOCK;
  if(nblocks > (64LL << 20)) {
    snprintf(err, cap, "文件过大，不支持边下边装");
    return -1;
  }
  nchunks = (int)((total + chunk_bytes - 1) / chunk_bytes);
  if(nchunks <= 0 || nchunks > 100000) {
    snprintf(err, cap, "文件分块数过多");
    return -1;
  }
  nsb = (total + INST_SB - 1) / INST_SB;
  if(nsb > (1024LL << 20)) {
    snprintf(err, cap, "文件过大，不支持边下边装");
    return -1;
  }
  ready = (unsigned char *)calloc((size_t)((nblocks + 7) / 8), 1);
  scnt = (unsigned int *)calloc((size_t)nsb, sizeof(unsigned int));
  if(!ready || !scnt) {
    free(ready);
    free(scnt);
    snprintf(err, cap, "内存不足");
    return -1;
  }

  pthread_mutex_lock(&g_lock);
  if(g_state == INST_STARTING) {
    pthread_mutex_unlock(&g_lock);
    free(ready);
    free(scnt);
    snprintf(err, cap, "上一次 InstallByPackage 调用还没返回");
    return -1;
  }
  if(g_state == INST_CALLED && !keep) {
    time_t now = time(NULL);

    if(g_requests == 0 || now - g_last_req < INST_IDLE_REPLACE) {
      pthread_mutex_unlock(&g_lock);
      free(ready);
      free(scnt);
      snprintf(err, cap, "上一次安装仍在进行（PS5 还在拉取），稍后再试");
      return -1;
    }
  }
  if(g_stream_on) {
    stream_reset_locked(keep);
  }
  /* 非保留模式：旧会话已经清理完，重建一个空的分块目录（放在
   * stream_reset_locked 之后，避免把新目录当旧目录删）。保留模式
   * （keep，暂停恢复重发安装）：目录和盘上未删的分块都要留着接着用。 */
  if(!keep) {
    inst_trim_purge_dir(dir);
  }
  if(mkdir(dir, 0777) != 0 && errno != EEXIST) {
    g_gen++;
    pthread_cond_broadcast(&g_scond);
    pthread_mutex_unlock(&g_lock);
    free(ready);
    free(scnt);
    snprintf(err, cap, "分块目录建不起来: %s", strerror(errno));
    return -1;
  }
  chmod(dir, 0777);
  if(stat(dir, &st) != 0) {
    g_gen++;
    pthread_cond_broadcast(&g_scond);
    pthread_mutex_unlock(&g_lock);
    free(ready);
    free(scnt);
    snprintf(err, cap, "分块目录不可用: %s", strerror(errno));
    return -1;
  }
  old = g_mhd;
  g_mhd = NULL;
  g_gen++;
  g_state = INST_STARTING;
  g_rc = 0;
  g_has_rc = 0;
  g_init_rc = 0;
  g_has_init_rc = 0;
  g_task_id = task_id;
  g_total = total;
  g_dev = st.st_dev;
  g_ino = st.st_ino;
  g_requests = 0;
  g_logged = 0;
  g_served = 0;
  g_last_req = time(NULL);
  g_url[0] = 0;
  snprintf(g_path, sizeof(g_path), "%s", dir);
  snprintf(g_name, sizeof(g_name), "%s", name);
  snprintf(g_msg, sizeof(g_msg), "正在启动边下边装（省空间）…");
  g_stream_on = 1;
  g_stream_task = task_id;
  g_stream_fd = -1;
  g_stream_total = total;
  g_stream_base_off = 0;
  g_stream_nblocks = nblocks;
  g_stream_n = (int)((total + SEG_BYTES - 1) / SEG_BYTES);
  g_stream_ready = ready;
  g_stream_finished = 0;
  g_stream_aborted = 0;
  g_stream_trim = 1;
  snprintf(g_trim_dir, sizeof(g_trim_dir), "%s", dir);
  g_trim_chunk = chunk_bytes;
  g_trim_nchunks = nchunks;
  g_served_cnt = scnt;
  g_served_nsb = nsb;
  g_trim_served_bytes = 0;
  g_trim_released = 0;
  g_evict_k = 1;
  g_trim_purged = 0;
  g_trim_refetch_log = 0;
  pthread_mutex_unlock(&g_lock);

  if(old) {
    MHD_stop_daemon(old);
  }
  mhd = inst_daemon_start(&port);
  if(!mhd) {
    pthread_mutex_lock(&g_lock);
    g_state = INST_FAILED;
    stream_reset_locked(keep);
    pthread_cond_broadcast(&g_scond);
    snprintf(g_msg, sizeof(g_msg), "回环 HTTP 源起不来: %s", strerror(errno));
    pthread_mutex_unlock(&g_lock);
    snprintf(err, cap, "回环 HTTP 源起不来: %s", strerror(errno));
    return -1;
  }

  pthread_mutex_lock(&g_lock);
  g_mhd = mhd;
  snprintf(g_url, sizeof(g_url), "http://127.0.0.1:%u%s", (unsigned)port,
           INST_URL_PATH);
  snprintf(g_msg, sizeof(g_msg), "回环源已就绪，正在调用 InstallByPackage…");
  pthread_mutex_unlock(&g_lock);
  boot_trace("边下边装（省空间）: %s → 回环源 %s，%lld 字节，分块 %lld MiB "
             "共 %d 块",
             name, g_url, total, chunk_bytes >> 20, nchunks);

  if(inst_spawn_call() != 0) {
    struct MHD_Daemon *stop = NULL;

    pthread_mutex_lock(&g_lock);
    stop = g_mhd;
    g_mhd = NULL;
    g_state = INST_FAILED;
    stream_reset_locked(keep);
    pthread_cond_broadcast(&g_scond);
    snprintf(g_msg, sizeof(g_msg), "无法创建安装线程");
    pthread_mutex_unlock(&g_lock);
    if(stop) {
      MHD_stop_daemon(stop);
    }
    snprintf(err, cap, "无法创建安装线程");
    return -1;
  }
  return 0;
}

/* ------------------------------------------------------------- 对外接口 */

void
inst_local_pull_diag(int task_id, char *out, size_t cap) {
  time_t now = time(NULL);

  if(!out || !cap) {
    return;
  }
  pthread_mutex_lock(&g_lock);
  snprintf(out, cap,
           "task_match=%d state=%d has_rc=%d rc=0x%X 请求=%d 未完成响应=%d "
           "去重已发=%lld/%lld MiB 累计已发=%lld MiB 数据静默=%lds 请求静默=%lds",
           g_task_id == task_id, g_state, g_has_rc, (unsigned)g_rc, g_requests,
           g_open_resp, g_local_uniq >> 20, g_total >> 20, g_served >> 20,
           (long)(now - (g_last_data > 0 ? g_last_data : g_last_req)),
           (long)(now - g_last_req));
  pthread_mutex_unlock(&g_lock);
}

/* 本机文件安装（inst_start_file）的 PS5 拉取是否已完成。调用方持有 g_lock。 */
static int
local_pull_finished_locked(time_t now) {
  long long last = g_last_data > 0 ? g_last_data : g_last_req;
  long long idle = (long long)now - last;
  int full = g_local_bits ? (g_local_uniq >= g_total)
                          : (g_total > 0 && g_served >= g_total);

  /* 流式会话（含存储压缩包偏移映射）下载数据还没下完时不算供数完成。
   * 只约束本次安装自己的流式会话：旧会话中止后残留的 g_stream_on /
   * g_stream_finished=0 不能影响后续本机文件安装的供数判定。 */
  if(g_stream_on && g_stream_task == g_task_id && !g_stream_aborted &&
     !g_stream_finished) {
    return 0;
  }
  /* 全部不同字节都发给 PS5 且 20 秒没有新数据即视为供数完成；PS5 若跳过
   * 了某些字节区间，退到"180 秒无任何数据且未完成响应清零"。 */
  if(full && idle >= 20) {
    return 1;
  }
  if(idle >= 180 && g_open_resp == 0) {
    return 1;
  }
  return 0;
}

int
inst_local_pull_done(int task_id) {
  int r = 0;
  time_t now = time(NULL);

  pthread_mutex_lock(&g_lock);
  if(task_id <= 0 || g_task_id != task_id) {
    r = -1;
  } else if(g_state == INST_REFUSED || g_state == INST_ABORTED ||
            g_state == INST_FAILED) {
    r = -1;
  } else if(g_state == INST_CALLED && g_has_rc && g_rc == 0 && g_requests > 0) {
    if(local_pull_finished_locked(now)) {
      r = 1;
    }
  }
  pthread_mutex_unlock(&g_lock);
  return r;
}

/* 0.19.0 待机保活：当前是否有一次由本 payload 发起、还没结束的安装。调用方
 * 持有 g_lock。USB 上已交给安装器的任务按“保活到装完”处理，就靠它。 */
static int
inst_active_locked(time_t now) {
  if(g_state == INST_STARTING) {
    return 1;
  }
  if(g_state != INST_CALLED || !g_has_rc || g_rc != 0) {
    return 0;
  }
  if(g_stream_on) {
    long long last;
    long long idle;

    if(g_stream_aborted) {
      return 0;
    }
    if(!g_stream_finished) {
      /* 边下边装：下载还没完，安装器随时会来拉数据。 */
      return 1;
    }
    /* 下载已完成，PS5 还在拉最后的数据；关闭全部连接并静默 30 秒才算完。 */
    last = g_last_data > 0 ? g_last_data : g_last_req;
    idle = (long long)now - last;
    return (idle >= 30 && g_open_resp == 0) ? 0 : 1;
  }
  /* 本机文件安装（下载后自动安装 / 压缩包最大 pkg）：PS5 还没来拉时最多等
   * 180 秒（安装器可能排队），来拉之后按供数完成判定。 */
  if(g_requests == 0) {
    long long start = g_last_req > 0 ? (long long)g_last_req : (long long)now;

    return ((long long)now - start) < 180 ? 1 : 0;
  }
  return local_pull_finished_locked(now) ? 0 : 1;
}

int
inst_active(void) {
  int r;
  time_t now = time(NULL);

  pthread_mutex_lock(&g_lock);
  r = inst_active_locked(now);
  pthread_mutex_unlock(&g_lock);
  return r;
}

int
inst_task_busy(int task_id) {
  int r;
  time_t now = time(NULL);

  pthread_mutex_lock(&g_lock);
  r = task_id > 0 && g_task_id == task_id && inst_active_locked(now);
  pthread_mutex_unlock(&g_lock);
  return r;
}

int
inst_start_file(const char *path, const char *name, int task_id, char *err,
                size_t cap) {
  struct stat st;
  struct MHD_Daemon *old = NULL;
  struct MHD_Daemon *mhd = NULL;
  unsigned short port = 0;
  pthread_t th;
  pthread_attr_t attr;
  int started;
  char iobuf[INST_PATH_MAX];

  if(err && cap) {
    err[0] = 0;
  }
  if(path && path[0]) {
    path = storage_io(path, iobuf, sizeof(iobuf));
  }
  if(!path || !path[0] || !name || !name[0]) {
    snprintf(err, cap, "缺少文件路径");
    return -1;
  }
  if(!inst_pkg_name(name)) {
    snprintf(err, cap, "只支持 .pkg / .fpkg");
    return -1;
  }
  if(stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
    snprintf(err, cap, "文件不存在或为空");
    return -1;
  }

  pthread_mutex_lock(&g_lock);
  if(g_state == INST_STARTING) {
    snprintf(err, cap, "上一次 InstallByPackage 调用还没返回");
    pthread_mutex_unlock(&g_lock);
    return -1;
  }
  if(g_state == INST_CALLED) {
    time_t now = time(NULL);
    if(g_requests == 0 || now - g_last_req < INST_IDLE_REPLACE) {
      snprintf(err, cap, "上一次安装仍在进行（PS5 还在拉取），稍后再试");
      pthread_mutex_unlock(&g_lock);
      return -1;
    }
  }
  if(g_stream_on) {
    stream_reset_locked(0);
  }
  old = g_mhd;
  g_mhd = NULL;
  g_gen++;
  g_state = INST_STARTING;
  g_rc = 0;
  g_has_rc = 0;
  g_init_rc = 0;
  g_has_init_rc = 0;
  g_task_id = task_id;
  g_total = (long long)st.st_size;
  g_dev = st.st_dev;
  g_ino = st.st_ino;
  g_requests = 0;
  g_logged = 0;
  g_served = 0;
  g_last_req = time(NULL);
  g_last_data = time(NULL);
  local_bits_free_locked();
  {
    long long n4k = (g_total + 4095) / 4096;
    size_t nb;

    if(n4k > 0 && n4k <= 268435456LL) {
      nb = (size_t)(n4k / 8 + (n4k % 8 ? 1 : 0));
      g_local_bits = (unsigned char *)calloc(nb, 1);
      if(g_local_bits) {
        g_local_n4k = n4k;
      }
    }
  }
  g_url[0] = 0;
  snprintf(g_path, sizeof(g_path), "%s", path);
  snprintf(g_name, sizeof(g_name), "%s", name);
  snprintf(g_msg, sizeof(g_msg), "正在启动本机回环 HTTP 源…");
  pthread_mutex_unlock(&g_lock);

  if(old) {
    MHD_stop_daemon(old);
  }

  mhd = inst_daemon_start(&port);
  if(!mhd) {
    pthread_mutex_lock(&g_lock);
    g_state = INST_FAILED;
    snprintf(g_msg, sizeof(g_msg), "回环 HTTP 源起不来: %s", strerror(errno));
    pthread_mutex_unlock(&g_lock);
    snprintf(err, cap, "%s", g_msg);
    return -1;
  }

  pthread_mutex_lock(&g_lock);
  g_mhd = mhd;
  snprintf(g_url, sizeof(g_url), "http://127.0.0.1:%u%s", (unsigned)port,
           INST_URL_PATH);
  snprintf(g_msg, sizeof(g_msg), "回环源已就绪，正在调用 InstallByPackage…");
  pthread_mutex_unlock(&g_lock);
  boot_trace("安装测试: %s（%s）→ 回环源 %s，%lld 字节", name, path, g_url,
             g_total);

  started = -1;
  if(pthread_attr_init(&attr) == 0) {
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256u * 1024u);
    started = pthread_create(&th, &attr, inst_call_thread, NULL);
    pthread_attr_destroy(&attr);
  } else {
    started = pthread_create(&th, NULL, inst_call_thread, NULL);
    if(started == 0) {
      pthread_detach(th);
    }
  }
  if(started != 0) {
    struct MHD_Daemon *stop = NULL;

    pthread_mutex_lock(&g_lock);
    stop = g_mhd;
    g_mhd = NULL;
    g_state = INST_FAILED;
    snprintf(g_msg, sizeof(g_msg), "无法创建安装线程");
    pthread_mutex_unlock(&g_lock);
    if(stop) {
      MHD_stop_daemon(stop);
    }
    snprintf(err, cap, "无法创建安装线程");
    return -1;
  }
  return 0;
}

static void
json_esc(char *dst, size_t cap, const char *src) {
  size_t o = 0;

  if(!cap) {
    return;
  }
  for(; src && *src && o + 2 < cap; src++) {
    unsigned char c = (unsigned char)*src;

    if(c == '"' || c == '\\') {
      dst[o++] = '\\';
      dst[o++] = (char)c;
    } else if(c < 0x20) {
      dst[o++] = ' ';
    } else {
      dst[o++] = (char)c;
    }
  }
  dst[o] = 0;
}

int
inst_json(char *out, size_t cap) {
  char name[INST_NAME_MAX * 2];
  char path[INST_PATH_MAX * 2];
  char msg[sizeof(g_msg) * 2];
  char url[sizeof(g_url) * 2];
  int state, has_rc, rc, has_init, init_rc, id, requests, gen;
  long long served, total;
  int streaming;
  int trim;
  long long released;
  int n;

  if(!out || !cap) {
    return -1;
  }
  pthread_mutex_lock(&g_lock);
  state = g_state;
  has_rc = g_has_rc;
  rc = g_rc;
  has_init = g_has_init_rc;
  init_rc = g_init_rc;
  id = g_task_id;
  gen = g_gen;
  requests = g_requests;
  served = g_served;
  total = g_total;
  streaming = g_stream_on && g_stream_task == g_task_id;
  trim = streaming && g_stream_trim;
  released = trim ? g_trim_released : 0;
  json_esc(name, sizeof(name), g_name);
  json_esc(path, sizeof(path), g_path);
  json_esc(msg, sizeof(msg), g_msg);
  json_esc(url, sizeof(url), g_url);
  pthread_mutex_unlock(&g_lock);

  n = snprintf(
      out, cap,
      "{\"ok\":true,\"state\":\"%s\",\"state_text\":\"%s\","
      "\"busy\":%s,\"active\":%s,\"id\":%d,\"gen\":%d,\"name\":\"%s\",\"path\":\"%s\","
      "\"url\":\"%s\",\"total\":%lld,\"requests\":%d,\"served\":%lld,"
      "\"stream\":%s,\"trim\":%s,\"released\":%lld,"
      "\"has_rc\":%s,\"rc_hex\":\"0x%08X\","
      "\"has_init_rc\":%s,\"init_rc_hex\":\"0x%08X\",\"msg\":\"%s\"}",
      state_name(state), state_text(state),
      state == INST_STARTING ? "true" : "false",
      (state == INST_STARTING || state == INST_CALLED) ? "true" : "false", id,
      gen, name, path, url, total, requests, served, streaming ? "true" : "false",
      trim ? "true" : "false", released,
      has_rc ? "true" : "false", (unsigned)rc, has_init ? "true" : "false",
      (unsigned)init_rc, msg);
  return n >= 0 && (size_t)n < cap ? 0 : -1;
}

void
inst_shutdown(void) {
  struct MHD_Daemon *mhd;

  pthread_mutex_lock(&g_lock);
  mhd = g_mhd;
  g_mhd = NULL;
  if(g_stream_on) {
    stream_reset_locked(0);
    g_gen++;
  }
  local_bits_free_locked();
  pthread_mutex_unlock(&g_lock);
  if(mhd) {
    MHD_stop_daemon(mhd);
  }
}

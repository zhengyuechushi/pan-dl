/* 单元测试：src/rarstream.c 的 RAR4/RAR5 头扫描与 Path B 顺序流式解压供数。
 *
 * 在主机（Windows / Linux）运行，不链 inst.c / httpc.c / boot.c：
 * - http_perform 用可控分块大小、可注入断网/暂停/取消的假网络替代；
 * - inst_stream_* 用记录 begin/mark/done/abort 顺序的假安装钩子替代；
 * - libarchive 链接的是 third_party/libarchive 里那 20 个文件（与正式 ELF 一致）。
 *
 * 运行参数：argv[1] = 测试样本目录（gen_rar_fixtures.py 生成 + 官方 fixture）。
 */

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef _WIN32
#include <direct.h>
#define mkdir(p, m) _mkdir(p)
#endif

#include "rarstream.h"
#include "wfmhelper.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    if(cond) {                                                                 \
      g_pass++;                                                                \
    } else {                                                                   \
      g_fail++;                                                                \
      printf("FAIL line %d: ", __LINE__);                                       \
      printf(__VA_ARGS__);                                                     \
      printf("\n");                                                            \
    }                                                                          \
  } while(0)

void
boot_trace(const char *fmt, ...) {
  (void)fmt; /* 测试静默 */
}

/* rarstream.c 默认回退引用的符号（测试全部注入 hook，不会调用到）。 */
int http_perform(const http_req *req, http_result *out) {
  (void)req; (void)out;
  return -1;
}
int inst_stream_begin(int id, const char *p, const char *n, long long t,
                      const unsigned char *b, const long long *pt, int k,
                      char *e, size_t c) {
  (void)id; (void)p; (void)n; (void)t; (void)b; (void)pt; (void)k; (void)e; (void)c;
  return -1;
}
void inst_stream_mark(int id, long long a, long long b) { (void)id; (void)a; (void)b; }
void inst_stream_done(int id) { (void)id; }
void inst_stream_abort(int id, const char *w) { (void)id; (void)w; }

static uint32_t
crc32_calc(const unsigned char *p, size_t n) {
  uint32_t c = 0xFFFFFFFFu;
  size_t i;
  int k;
  for(i = 0; i < n; i++) {
    c ^= p[i];
    for(k = 0; k < 8; k++) {
      c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1u)));
    }
  }
  return c ^ 0xFFFFFFFFu;
}

static unsigned char *
read_file(const char *path, size_t *out_n) {
  FILE *f = fopen(path, "rb");
  long sz;
  unsigned char *buf;

  *out_n = 0;
  if(!f) {
    return NULL;
  }
  fseek(f, 0, SEEK_END);
  sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if(sz <= 0) {
    fclose(f);
    return NULL;
  }
  buf = (unsigned char *)malloc((size_t)sz);
  if(!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
    free(buf);
    fclose(f);
    return NULL;
  }
  fclose(f);
  *out_n = (size_t)sz;
  return buf;
}

/* ---------------- 假网络与假安装钩子 ---------------- */

static unsigned char *g_net_data = NULL;
static size_t g_net_size = 0;
static long long g_mock_sent = 0; /* 交给 write 回调累计字节 */
static int g_chunk_max = 65536;
static int g_fail_at = -1;        /* 累计交付达到该字节后模拟断网返回 -1 */
static int g_pause_at = -1;       /* 累计交付达到该字节后模拟 dl_pause */
static int g_cancel_at = -1;      /* 累计交付达到该字节后模拟取消 */
static volatile int *g_cur_pause = NULL;
static volatile int *g_cur_cancel = NULL;
static long long g_first_range_from = -1;
static long long g_first_range_end = -1;
static int g_ignore_range = 0;    /* 模拟服务器忽略 Range 返回 HTTP 200 全文 */
static long long g_slow_from = -1; /* 让该 range_from 的请求先睡 g_slow_ms 再发数据（模拟乱序） */
static int g_slow_ms = 0;
static long long g_range_reqs = 0; /* range_end>0 的请求次数（原子计数） */
static long long g_sleep_us = 0;   /* 每次 write 回调前的限速微秒数（模拟网络带宽） */

static int
fake_http(const http_req *req, http_result *out) {
  long long pos = g_ignore_range ? 0 : req->range_from;
  long long end = (long long)g_net_size;
  size_t seed = 12345;

  if(req->range_end > 0) {
    __atomic_fetch_add(&g_range_reqs, 1, __ATOMIC_RELAXED);
  }
  if(g_slow_ms > 0 && req->range_from == g_slow_from) {
    struct timespec ts;

    ts.tv_sec = g_slow_ms / 1000;
    ts.tv_nsec = (long)(g_slow_ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
  }
  if(g_first_range_from < 0) {
    __atomic_store_n(&g_first_range_from, req->range_from, __ATOMIC_RELAXED);
    __atomic_store_n(&g_first_range_end, req->range_end, __ATOMIC_RELAXED);
  }
  if(!g_ignore_range && req->range_end > 0 && req->range_end + 1 < end) {
    end = req->range_end + 1;
  }
  memset(out, 0, sizeof(*out));
  out->status = (g_ignore_range || (req->range_from == 0 && req->range_end == 0))
                  ? 200 : 206;
  while(pos < end) {
    size_t want;
    size_t n;
    long long sleep_us = __atomic_load_n(&g_sleep_us, __ATOMIC_RELAXED);
    if(sleep_us > 0) {
      struct timespec ts;
      ts.tv_sec = sleep_us / 1000000;
      ts.tv_nsec = (long)(sleep_us % 1000000) * 1000L;
      nanosleep(&ts, NULL);
    }

    if(req->abort_group && *req->abort_group) {
      out->status = 0;
      snprintf(out->err, sizeof(out->err), "aborted");
      return -1;
    }
    if(req->abort && *req->abort) {
      out->status = 0;
      snprintf(out->err, sizeof(out->err), "user abort");
      return -1;
    }
    if(g_pause_at >= 0 &&
       __atomic_load_n(&g_mock_sent, __ATOMIC_RELAXED) >= g_pause_at) {
      if(g_cur_pause) {
        *g_cur_pause = 1;
      }
      if(g_cur_cancel) {
        *g_cur_cancel = 1; /* dl_pause 同时置 pause 与 cancel */
      }
      out->status = 0;
      snprintf(out->err, sizeof(out->err), "paused");
      return -1;
    }
    if(g_cancel_at >= 0 &&
       __atomic_load_n(&g_mock_sent, __ATOMIC_RELAXED) >= g_cancel_at) {
      if(g_cur_cancel) {
        *g_cur_cancel = 1;
      }
      out->status = 0;
      snprintf(out->err, sizeof(out->err), "canceled");
      return -1;
    }
    if(g_fail_at >= 0 &&
       __atomic_load_n(&g_mock_sent, __ATOMIC_RELAXED) >= g_fail_at) {
      out->status = 0;
      snprintf(out->err, sizeof(out->err), "simulated network drop");
      return -1;
    }

    seed = seed * 1103515245u + 12345u;
    want = 1024u + (size_t)((seed >> 16) % 49152u);
    if(g_chunk_max > 0 && want > (size_t)g_chunk_max) {
      want = (size_t)g_chunk_max;
    }
    n = (size_t)(end - pos);
    if(n > want) {
      n = want;
    }
    if(req->write(req->write_ctx, g_net_data + pos, n) != 0) {
      /* 与真实 http_perform 的 copy_body 一致：cb 非零 → 传输失败返回 -1 */
      out->status = 0;
      snprintf(out->err, sizeof(out->err), "write cb aborted");
      return -1;
    }
    pos += (long long)n;
    __atomic_fetch_add(&g_mock_sent, (long long)n, __ATOMIC_RELAXED);
  }
  out->received = g_mock_sent;
  return 0;
}

static int g_begin_calls = 0;
static int g_done_calls = 0;
static int g_abort_calls = 0;
static int g_mark_calls = 0;
static int g_begin_fail = 0;
static long long g_last_end = 0;
static long long g_begun_total = 0;
static char g_begun_name[256];

static int
fake_begin(int task_id, const char *path, const char *name, long long total,
           char *err, size_t cap) {
  struct stat st;

  (void)task_id;
  g_begin_calls++;
  if(stat(path, &st) != 0 || (long long)st.st_size != total) {
    snprintf(err, cap, "mock begin: file not preallocated to %lld", total);
    return -1;
  }
  if(g_begin_fail) {
    snprintf(err, cap, "mock installer busy");
    return -1;
  }
  g_begun_total = total;
  g_last_end = 0;
  snprintf(g_begun_name, sizeof(g_begun_name), "%s", name);
  return 0;
}

static void
fake_mark(int task_id, long long old_pos, long long new_pos) {
  (void)task_id;
  if(new_pos < old_pos || old_pos != g_last_end || new_pos > g_begun_total) {
    /* 标记乱序/倒退说明坐标有问题，记为一次 begin 异常让测试失败 */
    g_mark_calls = -1000000;
    return;
  }
  g_last_end = new_pos;
  g_mark_calls++;
}

static void
fake_done(int task_id) {
  (void)task_id;
  g_done_calls++;
}

static void
fake_abort(int task_id, const char *why) {
  (void)task_id;
  (void)why;
  g_abort_calls++;
}

static void
reset_mocks(unsigned char *data, size_t size) {
  rar_inst_hooks hooks = { fake_begin, fake_mark, fake_done, fake_abort };
  g_net_data = data;
  g_net_size = size;
  g_mock_sent = 0;
  g_chunk_max = 65536;
  g_fail_at = -1;
  g_pause_at = -1;
  g_cancel_at = -1;
  g_cur_pause = NULL;
  g_cur_cancel = NULL;
  g_begin_calls = 0;
  g_done_calls = 0;
  g_abort_calls = 0;
  g_mark_calls = 0;
  g_begin_fail = 0;
  g_last_end = 0;
  g_begun_total = 0;
  g_begun_name[0] = 0;
  g_first_range_from = -1;
  g_first_range_end = -1;
  g_ignore_range = 0;
  g_slow_from = -1;
  g_slow_ms = 0;
  __atomic_store_n(&g_range_reqs, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g_sleep_us, 0, __ATOMIC_RELAXED);
  rar_stream_set_test_hooks(fake_http, &hooks);
}

/* ---------------- 文件 CRC 辅助 ---------------- */

static int
file_crc(const char *path, long long *out_size, uint32_t *out_crc) {
  FILE *f = fopen(path, "rb");
  unsigned char buf[65536];
  size_t n;
  long long total = 0;

  if(!f) {
    return -1;
  }
  {
    uint32_t c = 0xFFFFFFFFu;
    while((n = fread(buf, 1, sizeof(buf), f)) > 0) {
      size_t i;
      int k;
      for(i = 0; i < n; i++) {
        c ^= buf[i];
        for(k = 0; k < 8; k++) {
          c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1u)));
        }
      }
      total += (long long)n;
    }
    fclose(f);
    *out_size = total;
    *out_crc = c ^ 0xFFFFFFFFu;
  }
  return 0;
}

static int
scan_whole(const char *dir, const char *fname, rar_pkg_info *info, char *reason,
           size_t rcap) {
  char path[1024];
  size_t n = 0;
  unsigned char *b;
  long long next_off = 0;
  int rc;

  snprintf(path, sizeof(path), "%s/%s", dir, fname);
  b = read_file(path, &n);
  if(!b) {
    snprintf(reason, rcap, "打不开样本 %s", path);
    return RAR_SCAN_NO;
  }
  rc = rar_scan_at(b, n, 0, (long long)n, info, &next_off, reason, rcap, 0);
  free(b);
  return rc;
}

/* 模拟 dl_rar_attempt 的小窗口跳读：64 KiB 窗口按 *next_off 跳块边界。 */
static int
scan_windowed(const char *dir, const char *fname, size_t winsz, rar_pkg_info *info,
              char *reason, size_t rcap) {
  char path[1024];
  size_t n = 0;
  unsigned char *b;
  long long win_off = 0;
  int fmt = 0;
  int rc = RAR_SCAN_NO;
  int step;

  snprintf(path, sizeof(path), "%s/%s", dir, fname);
  b = read_file(path, &n);
  if(!b) {
    snprintf(reason, rcap, "打不开样本 %s", path);
    return RAR_SCAN_NO;
  }
  for(step = 0; step < 20000; step++) {
    size_t len = (size_t)((long long)n - win_off);
    long long next_off = win_off;

    if(len > winsz) {
      len = winsz;
    }
    if(fmt == 0 && win_off == 0 && len >= 8) {
      if(memcmp(b, "Rar!\x1a\x07\x01\x00", 8) == 0) {
        fmt = 5;
      } else if(memcmp(b, "Rar!\x1a\x07\x00", 7) == 0) {
        fmt = 4;
      }
    }
    rc = rar_scan_at(b + win_off, len, win_off, (long long)n, info, &next_off,
                     reason, rcap, fmt);
    if(rc != RAR_SCAN_MORE) {
      break;
    }
    if(next_off <= win_off || next_off >= (long long)n) {
      rc = RAR_SCAN_NO;
      snprintf(reason, rcap, "窗口步进未前进 next_off=%lld win_off=%lld", next_off, win_off);
      break;
    }
    win_off = next_off;
  }
  free(b);
  return rc;
}

static int
file_exists(const char *path) {
  struct stat st;
  return stat(path, &st) == 0;
}

static char *
out_path_for(const char *dir, const char *name) {
  static char buf[1200];
  snprintf(buf, sizeof(buf), "%s/%s", dir, name);
  return buf;
}

static int
scan_whole_bytes(unsigned char *b, size_t n, rar_pkg_info *info) {
  char reason[128];
  long long next_off = 0;
  return rar_scan_at(b, n, 0, (long long)n, info, &next_off, reason,
                     sizeof(reason), 0) == RAR_SCAN_FOUND;
}

static uint64_t
expect_pkg_crc(const char *dir, const char *pkg_name, long long *exp_size) {
  char path[1024];
  FILE *f;
  char name[256];
  unsigned long long sz, crc;

  snprintf(path, sizeof(path), "%s/expected.txt", dir);
  f = fopen(path, "r");
  if(!f) {
    return 0;
  }
  while(fscanf(f, "%255s %llu %llu", name, &sz, &crc) == 3) {
    if(strcmp(name, pkg_name) == 0) {
      fclose(f);
      *exp_size = (long long)sz;
      return (uint64_t)crc;
    }
  }
  fclose(f);
  return 0;
}

static int
run_ok_and_verify(const char *work, const char *dir, unsigned char *rar,
                  size_t rar_sz, const char *inner_pkg, const char *exp_pkg,
                  long long exp_size, uint32_t exp_crc, int chunk_max) {
  rar_stream_req req;
  char err[256];
  char out_path[1200];
  long long got_size = 0;
  uint32_t got_crc = 0;
  int rc;

  (void)dir;
  snprintf(out_path, sizeof(out_path), "%s/%s", work, inner_pkg);
  remove(out_path);

  reset_mocks(rar, rar_sz);
  g_chunk_max = chunk_max;
  memset(&req, 0, sizeof(req));
  req.url = "http://mock/rar";
  req.out_dir = work;
  req.rar_total = (long long)rar_sz;
  {
    rar_pkg_info pi;
    long long noff = 0;
    char rsn[128];
    if(rar_scan_at(rar, rar_sz, 0, (long long)rar_sz, &pi, &noff, rsn,
                   sizeof(rsn), 0) == RAR_SCAN_FOUND) {
      req.has_crc = pi.has_crc;
      req.expected_crc = pi.crc32;
    }
  }
  req.task_id = 77;
  req.read_ms = 5000;

  err[0] = 0;
  rc = rar_stream_run(&req, err, sizeof(err));
  CHECK(rc == RAR_RUN_OK, "%s Path B 返回 %d err=%s", exp_pkg, rc, err);
  CHECK(g_begin_calls == 1 && g_done_calls == 1 && g_abort_calls == 0,
        "%s 钩子计数 begin=%d done=%d abort=%d", exp_pkg, g_begin_calls,
        g_done_calls, g_abort_calls);
  CHECK(g_mark_calls > 0 && g_last_end == exp_size && strcmp(g_begun_name, inner_pkg) == 0,
        "%s mark 最终位置 %lld/%lld name=%s", exp_pkg, g_last_end, exp_size,
        g_begun_name);
  if(file_crc(out_path, &got_size, &got_crc) == 0) {
    CHECK(got_size == exp_size && got_crc == exp_crc,
          "%s 解压文件校验 size=%lld/%lld crc=%08x/%08x", exp_pkg, got_size,
          exp_size, got_crc, exp_crc);
  } else {
    CHECK(0, "%s 解压结果文件不存在 %s", exp_pkg, out_path);
  }
  return rc;
}

/* ===================== ZIP 扫描与 Deflate 流式供数测试 ===================== */

typedef struct {
  const unsigned char *p;
  size_t n;
} mem_zip_file;

static int
mem_zip_rd(void *vctx, long long off, size_t len, unsigned char *dst) {
  mem_zip_file *f = (mem_zip_file *)vctx;

  if(!f || !f->p || off < 0 || (uint64_t)off > (uint64_t)f->n ||
     (uint64_t)len > (uint64_t)f->n - (uint64_t)off) {
    return -1;
  }
  memcpy(dst, f->p + off, len);
  return 0;
}

/* 不落盘的 >4 GiB ZIP64 稀疏逻辑视图：只需响应尾窗、CD 和 30B 局部头三类读 */
typedef struct {
  long long file_size;
  long long lho;
  long long cd_off;
  unsigned char lh[30];
  unsigned char cdb[512];
  size_t cd_len;
  unsigned char tail[65557];
  size_t tail_len;
  long long tail_off;
} fake_big_zip;

static int
fake_big_rd(void *vctx, long long off, size_t len, unsigned char *dst) {
  fake_big_zip *z = (fake_big_zip *)vctx;

  if(off >= z->tail_off && (uint64_t)(off - z->tail_off) <= (uint64_t)z->tail_len &&
     (uint64_t)len <= (uint64_t)z->tail_len - (uint64_t)(off - z->tail_off)) {
    memcpy(dst, z->tail + (off - z->tail_off), len);
    return 0;
  }
  if(off == z->lho && len == 30) {
    memcpy(dst, z->lh, 30);
    return 0;
  }
  return -1;
}

static void
put_u16(unsigned char *p, unsigned v) {
  p[0] = (unsigned char)(v & 0xff);
  p[1] = (unsigned char)((v >> 8) & 0xff);
}
static void
put_u32(unsigned char *p, uint32_t v) {
  put_u16(p, v & 0xffff);
  put_u16(p + 2, (v >> 16) & 0xffff);
}
static void
put_u64(unsigned char *p, uint64_t v) {
  put_u32(p, (uint32_t)(v & 0xffffffffu));
  put_u32(p + 4, (uint32_t)(v >> 32));
}

static void
setup_zip_req(rar_stream_req *req, const rar_pkg_info *info, long long zip_total,
              const char *out_dir, int task_id, volatile int *cancel,
              volatile int *pause) {
  memset(req, 0, sizeof(*req));
  req->url = "http://mock/zip";
  req->out_dir = out_dir;
  req->method = info->method;
  req->rar_total = zip_total;
  req->has_crc = info->has_crc;
  req->expected_crc = info->crc32;
  req->start_off = info->data_off;
  req->pack_bytes = info->pack_size;
  req->pkg_size = info->pkg_size;
  req->pkg_name = info->pkg_name;
  req->task_id = task_id;
  req->cancel = cancel;
  req->pause = pause;
  req->read_ms = 30000;
}

/* 扫描 zipfile + 用 zip_stream_run 解压并逐字节比对 expected_file 原始 pkg */
static void
check_zip_deflate_ok(const char *zdir, const char *work, const char *zname,
                     const char *ename, int chunk_max, int task_id) {
  char zp[1200], ep[1200], outp[1200], tmpp[1200];
  size_t zn = 0, en = 0;
  unsigned char *zb;
  unsigned char *eb = NULL;
  rar_pkg_info info;
  char reason[200];
  rar_stream_req req;
  int rc = -999;

  snprintf(zp, sizeof(zp), "%s/%s", zdir, zname);
  zb = read_file(zp, &zn);
  snprintf(ep, sizeof(ep), "%s/%s", zdir, ename);
  eb = read_file(ep, &en);
  if(!zb || !eb) {
    CHECK(0, "读取测试样本失败 %s / %s", zp, ep);
    free(zb);
    free(eb);
    return;
  }
  {
    mem_zip_file mf = { zb, zn };

    memset(&info, 0, sizeof(info));
    reason[0] = 0;
    CHECK(zip_scan_pkg(mem_zip_rd, &mf, (long long)zn, &info, reason,
                       sizeof(reason)) == RAR_SCAN_FOUND,
          "ZIP %s 扫描 FOUND：%s", zname, reason);
  }
  snprintf(outp, sizeof(outp), "%s/%s", work, info.pkg_name);
  snprintf(tmpp, sizeof(tmpp), "%s/.pandl-rarpkg-%d.part", work, task_id);
  remove(outp);
  remove(tmpp);

  reset_mocks(zb, zn);
  g_chunk_max = chunk_max;
  setup_zip_req(&req, &info, (long long)zn, work, task_id, NULL, NULL);
  rc = zip_stream_run(&req, reason, sizeof(reason));
  {
    size_t on = 0;
    unsigned char *ob = file_exists(outp) ? read_file(outp, &on) : NULL;
    int same = ob && on == en && memcmp(ob, eb, en) == 0;

    free(ob);
    CHECK(rc == RAR_RUN_OK && same && g_done_calls == 1 && g_abort_calls == 0 &&
          g_last_end == (long long)en && g_mark_calls > 0 &&
          file_exists(tmpp) == 0,
          "ZIP %s 流式解压逐字节一致 rc=%d same=%d done=%d abort=%d last=%lld/%zu err=%s",
          zname, rc, same, g_done_calls, g_abort_calls, g_last_end, en, reason);
  }
  if(g_first_range_from != info.data_off ||
     g_first_range_end != info.data_off + info.pack_size - 1) {
    CHECK(0, "ZIP %s Range 请求范围不对 from=%lld 期望 %lld to=%lld 期望 %lld",
          zname, g_first_range_from, info.data_off, g_first_range_end,
          info.data_off + info.pack_size - 1);
  } else {
    CHECK(1, "ZIP %s 网络只拉 pkg 压缩数据区间 [%lld,%lld]",
          zname, g_first_range_from, g_first_range_end);
  }
  remove(outp);
  free(zb);
  free(eb);
}

static void
run_zip_tests(const char *zdir, const char *base_work) {
  char work[1000];
  char zp[1200], ep[1200], outp[1200], tmpp[1200];
  char reason[200];
  rar_pkg_info info;

  snprintf(work, sizeof(work), "%s/zip_work", base_work);
  mkdir(work, 0777);
  printf("== ZIP 头扫描与流式解压 ==\n");

  CHECK(zip_name_is_zip("a.zip") && zip_name_is_zip("a.ZIP") &&
        zip_name_is_zip("dir/a.Zip") && !zip_name_is_zip("a.zip.part") &&
        !zip_name_is_zip("a.rar") && !zip_name_is_zip(NULL),
        "zip_name_is_zip 后缀判断");

  /* 扫描字段校验：stored */
  {
    size_t zn = 0, en = 0;
    snprintf(zp, sizeof(zp), "%s/stored.zip", zdir);
    snprintf(ep, sizeof(ep), "%s/stored.pkg", zdir);
    unsigned char *zb = read_file(zp, &zn);
    unsigned char *eb = read_file(ep, &en);

    if(zb && eb) {
      mem_zip_file mf = { zb, zn };

      memset(&info, 0, sizeof(info));
      CHECK(zip_scan_pkg(mem_zip_rd, &mf, (long long)zn, &info, reason,
                         sizeof(reason)) == RAR_SCAN_FOUND,
            "stored.zip FOUND %s", reason);
      CHECK(info.format == 0 && info.method == 0 && info.solid == 0 &&
            info.encrypted == 0 && info.pkg_size == (long long)en &&
            info.pack_size == (long long)en &&
            strcmp(info.pkg_name, "game.pkg") == 0 &&
            info.has_crc == 1 && info.crc32 == crc32_calc(eb, en) &&
            info.data_off > 0 &&
            info.data_off + info.pack_size <= (long long)zn &&
            memcmp(zb + info.data_off, eb, en) == 0,
            "stored.zip 字段精确（data_off=%lld 指向 pkg 原数据）", info.data_off);
    }
    free(zb);
    free(eb);
  }

  /* 各压缩级别与策略（真实 zlib raw deflate 流） */
  check_zip_deflate_ok(zdir, work, "deflate6.zip", "deflate6.pkg", 65536, 201);
  check_zip_deflate_ok(zdir, work, "fixed9.zip", "fixed9.pkg", 65536, 202);
  check_zip_deflate_ok(zdir, work, "huffonly.zip", "huffonly.pkg", 4096, 203);
  check_zip_deflate_ok(zdir, work, "rle.zip", "rle.pkg", 1024, 204);
  check_zip_deflate_ok(zdir, work, "lvl1.zip", "lvl1.pkg", 65536, 205);
  /* data descriptor bit 3 + 局部头 5000B extra 填充 + 3 字节网络碎块 */
  check_zip_deflate_ok(zdir, work, "dd_pkg.zip", "dd_pkg.pkg", 3, 206);
  /* ZIP64 EOCD + ZIP64 extra + 前面有 readme.txt 条目 */
  check_zip_deflate_ok(zdir, work, "zip64.zip", "zip64_pkg.pkg", 16384, 207);

  /* 扫描拒绝类：加密 flag / AES / bzip2 方法 / 无 pkg / 伪非 zip */
  {
    const char *bad[] = { "encrypted_flag.zip", "aes_extra.zip", "method12.zip",
                          "nopkg.zip" };
    size_t k;
    for(k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
      size_t zn = 0;
      unsigned char *zb;
      mem_zip_file mf;
      int rc2;

      snprintf(zp, sizeof(zp), "%s/%s", zdir, bad[k]);
      zb = read_file(zp, &zn);
      mf.p = zb;
      mf.n = zn;
      memset(&info, 0, sizeof(info));
      reason[0] = 0;
      rc2 = zb ? zip_scan_pkg(mem_zip_rd, &mf, (long long)zn, &info, reason,
                              sizeof(reason)) : RAR_SCAN_FOUND;
      CHECK(rc2 == RAR_SCAN_NO && reason[0] != 0,
            "%s 正确拒绝（rc=%d 原因：%s）", bad[k], rc2, reason);
      free(zb);
    }
    {
      mem_zip_file small_empty = { NULL, 100 };
      CHECK(zip_scan_pkg(mem_zip_rd, &small_empty, 100, &info, reason, sizeof(reason)) != RAR_SCAN_FOUND &&
            zip_scan_pkg(NULL, &small_empty, 100, &info, reason, sizeof(reason)) != RAR_SCAN_FOUND,
            "非法回调或损坏尾部安全拒绝");
    }
  }
  {
  /* 65500B 大注释 EOCD 定位 */
    size_t zn = 0;
    snprintf(zp, sizeof(zp), "%s/bigcomment.zip", zdir);
    unsigned char *zb = read_file(zp, &zn);

    if(zb) {
      mem_zip_file mf = { zb, zn };

      CHECK(zip_scan_pkg(mem_zip_rd, &mf, (long long)zn, &info, reason,
                         sizeof(reason)) == RAR_SCAN_FOUND && info.method == 0,
            "65500 字节大注释 EOCD 定位正确");
      free(zb);
    }
  }

  /* >4 GiB ZIP64（data_off 与 local header 偏移均超 32 位） */
  {
    fake_big_zip z;
    const long long lho = 0x100000400LL; /* 4 GiB + 1024 */
    const long long pkg_sz = 64LL * 1024 * 1024;
    const char *fn = "big4g.pkg";
    const size_t nlen = strlen(fn);
    long long expected_data_off = lho + 30 + (long long)nlen + 12;

    memset(&z, 0, sizeof(z));
    z.lho = lho;
    put_u32(z.lh, 0x04034b50u);
    put_u16(z.lh + 4, 45);
    put_u16(z.lh + 6, 0);
    put_u16(z.lh + 8, 0);
    put_u32(z.lh + 14, 0x12345678u);
    put_u32(z.lh + 18, 0xffffffffu);
    put_u32(z.lh + 22, 0xffffffffu);
    put_u16(z.lh + 26, (unsigned)nlen);
    put_u16(z.lh + 28, 12);

    /* 直接把 CD 项也放进 tail 缓冲（在 ZIP64 EOCD 之前紧邻） */
    z.cd_off = lho + 30 + (long long)nlen + 12 + pkg_sz + 1024;
    {
      long long z64_off = z.cd_off + (long long)(46 + nlen + 28);
      long long loc_off = z64_off + 56;
      long long eocd_off = loc_off + 20;
      size_t cpos;
      unsigned char *cdp;
      unsigned char z64tlv[28];

      z.file_size = eocd_off + 22;
      z.tail_off = z.file_size - (long long)sizeof(z.tail);
      z.tail_len = sizeof(z.tail);
      memset(z.tail, 0, sizeof(z.tail));

      cpos = (size_t)(z.cd_off - z.tail_off);
      cdp = z.tail + cpos;
      memset(z64tlv, 0, sizeof(z64tlv));
      put_u16(z64tlv, 0x0001);
      put_u16(z64tlv + 2, 24);
      put_u64(z64tlv + 4, (uint64_t)pkg_sz);
      put_u64(z64tlv + 12, (uint64_t)pkg_sz);
      put_u64(z64tlv + 20, (uint64_t)lho);

      put_u32(cdp, 0x02014b50u);
      put_u16(cdp + 4, 45);
      put_u16(cdp + 6, 45);
      put_u32(cdp + 16, 0x12345678u);
      put_u32(cdp + 20, 0xffffffffu);
      put_u32(cdp + 24, 0xffffffffu);
      put_u16(cdp + 28, (unsigned)nlen);
      put_u16(cdp + 30, 28);
      put_u32(cdp + 42, 0xffffffffu);
      memcpy(cdp + 46, fn, nlen);
      memcpy(cdp + 46 + nlen, z64tlv, 28);

      {
        size_t p = (size_t)(z64_off - z.tail_off);
        unsigned char *l = z.tail + loc_off - z.tail_off;
        unsigned char *e = z.tail + eocd_off - z.tail_off;

        put_u32(z.tail + p, 0x06064b50u);
        put_u64(z.tail + p + 4, 44);
        put_u16(z.tail + p + 12, 45);
        put_u16(z.tail + p + 14, 45);
        put_u64(z.tail + p + 24, 1);
        put_u64(z.tail + p + 32, 1);
        put_u64(z.tail + p + 40, (uint64_t)(46 + nlen + 28));
        put_u64(z.tail + p + 48, (uint64_t)z.cd_off);

        put_u32(l, 0x07064b50u);
        put_u64(l + 8, (uint64_t)z64_off);
        put_u32(l + 16, 1);

        put_u32(e, 0x06054b50u);
        put_u16(e + 8, 0xffff);
        put_u16(e + 10, 0xffff);
        put_u32(e + 12, 0xffffffffu);
        put_u32(e + 16, 0xffffffffu);
      }
    }
    memset(&info, 0, sizeof(info));
    CHECK(zip_scan_pkg(fake_big_rd, &z, z.file_size, &info, reason,
                       sizeof(reason)) == RAR_SCAN_FOUND,
          ">4GiB ZIP64 扫描 FOUND：%s", reason);
    CHECK(info.data_off == expected_data_off &&
          info.pkg_size == pkg_sz && info.pack_size == pkg_sz &&
          info.method == 0 && info.crc32 == 0x12345678u && info.has_crc == 1 &&
          strcmp(info.pkg_name, "big4g.pkg") == 0,
          ">4GiB ZIP64 data_off 64 位精确（got %lld 期望 %lld）",
          info.data_off, expected_data_off);
  }

  /* ---- zip_stream_run 异常路径与流控 ---- */
  {
    /* CRC 错（deflate 本身完好）→ 自检 CRC32 必须拦下 */
    size_t zn = 0;
    snprintf(zp, sizeof(zp), "%s/badcrc.zip", zdir);
    unsigned char *zb = read_file(zp, &zn);

    if(zb) {
      mem_zip_file mf = { zb, zn };
      rar_stream_req req;
      int rc;

      memset(&info, 0, sizeof(info));
      zip_scan_pkg(mem_zip_rd, &mf, (long long)zn, &info, reason, sizeof(reason));
      snprintf(outp, sizeof(outp), "%s/%s", work, info.pkg_name);
      snprintf(tmpp, sizeof(tmpp), "%s/.pandl-rarpkg-%d.part", work, 301);
      remove(outp);
      reset_mocks(zb, zn);
      setup_zip_req(&req, &info, (long long)zn, work, 301, NULL, NULL);
      rc = zip_stream_run(&req, reason, sizeof(reason));
      CHECK(rc == RAR_RUN_FORMAT && g_done_calls == 0 && g_abort_calls == 1 &&
            !file_exists(outp) && !file_exists(tmpp),
            "中央目录 CRC32 不符被自检拦截 rc=%d abort=%d err=%s", rc,
            g_abort_calls, reason);

      /* 数据区翻转一字节 → 解压失败或 CRC 失败，绝不报完成 */
      if(info.pack_size > 4) {
        zb[(size_t)info.data_off + (size_t)(info.pack_size / 2)] ^= 0xFF;
        remove(outp);
        reset_mocks(zb, zn);
        setup_zip_req(&req, &info, (long long)zn, work, 302, NULL, NULL);
        rc = zip_stream_run(&req, reason, sizeof(reason));
        CHECK(rc != RAR_RUN_OK && g_done_calls == 0 &&
              !file_exists(outp) && !file_exists(tmpp),
              "压缩数据翻转字节不报完成 rc=%d done=%d", rc, g_done_calls);
      }
      free(zb);
    }
  }

  /* 暂停 / 取消 / 断网 / begin 失败 / 服务端忽略 Range */
  {
    size_t zn = 0;
    snprintf(zp, sizeof(zp), "%s/dd_pkg.zip", zdir);
    unsigned char *zb = read_file(zp, &zn);

    if(zb) {
      mem_zip_file mf = { zb, zn };
      rar_stream_req req;
      int rc;

      memset(&info, 0, sizeof(info));
      zip_scan_pkg(mem_zip_rd, &mf, (long long)zn, &info, reason, sizeof(reason));
      snprintf(outp, sizeof(outp), "%s/%s", work, info.pkg_name);
      snprintf(tmpp, sizeof(tmpp), "%s/.pandl-rarpkg-%d.part", work, 303);

      /* 暂停（同时置 pause=1 cancel=1 模拟 dl_pause） */
      {
        volatile int pv = 0, cv = 0;

        remove(outp);
        reset_mocks(zb, zn);
        g_chunk_max = 512;
        g_pause_at = (int)(info.pack_size / 3);
        g_cur_pause = &pv;
        g_cur_cancel = &cv;
        setup_zip_req(&req, &info, (long long)zn, work, 303, &cv, &pv);
        rc = zip_stream_run(&req, reason, sizeof(reason));
        CHECK(rc == RAR_RUN_PAUSED && g_done_calls == 0 &&
              !file_exists(outp) && !file_exists(tmpp),
              "ZIP 流式中途暂停返回 PAUSED 并清理临时文件 rc=%d", rc);
      }
      /* 取消 */
      {
        volatile int cv = 0;

        reset_mocks(zb, zn);
        g_chunk_max = 512;
        g_cancel_at = (int)(info.pack_size / 3);
        g_cur_cancel = &cv;
        setup_zip_req(&req, &info, (long long)zn, work, 303, &cv, NULL);
        rc = zip_stream_run(&req, reason, sizeof(reason));
        CHECK(rc == RAR_RUN_CANCELED && g_done_calls == 0 &&
              !file_exists(outp) && !file_exists(tmpp),
              "ZIP 流式中途取消返回 CANCELED rc=%d", rc);
      }
      /* 断网（只作用于 pkg 数据起点之后：先把 0 数据 offset 推进再断） */
      reset_mocks(zb, zn);
      g_chunk_max = 512;
      g_fail_at = 4096;
      setup_zip_req(&req, &info, (long long)zn, work, 303, NULL, NULL);
      rc = zip_stream_run(&req, reason, sizeof(reason));
      CHECK(rc == RAR_RUN_NET && g_done_calls == 0 &&
            !file_exists(outp) && !file_exists(tmpp),
            "ZIP 流式断网返回 NET 并清理临时文件 rc=%d", rc);

      /* begin 失败 → RAR_RUN_BEGIN 供上层退回普通下载 */
      reset_mocks(zb, zn);
      g_begin_fail = 1;
      setup_zip_req(&req, &info, (long long)zn, work, 303, NULL, NULL);
      rc = zip_stream_run(&req, reason, sizeof(reason));
      CHECK(rc == RAR_RUN_BEGIN && g_done_calls == 0 && g_abort_calls == 0 &&
            !file_exists(outp) && !file_exists(tmpp),
            "ZIP begin 失败返回 BEGIN 可退回普通下载 rc=%d", rc);

      /* 服务端忽略 Range 返回 200 全文 → 不能当作 ZIP 解压成功 */
      reset_mocks(zb, zn);
      g_ignore_range = 1;
      setup_zip_req(&req, &info, (long long)zn, work, 303, NULL, NULL);
      rc = zip_stream_run(&req, reason, sizeof(reason));
      CHECK(rc != RAR_RUN_OK && g_done_calls == 0 &&
            !file_exists(outp) && !file_exists(tmpp),
            "服务端忽略 Range 返回 HTTP 200 时不误报成功 rc=%d", rc);
      free(zb);
    }
  }

  /* 多文件 ZIP 中目标 pkg 在前：解压完即停，不下载后面 40 MiB 无关文件 */
  {
    size_t zn = 0, en = 0;
    snprintf(zp, sizeof(zp), "%s/early_stop.zip", zdir);
    snprintf(ep, sizeof(ep), "%s/early_pkg.pkg", zdir);
    unsigned char *zb = read_file(zp, &zn);
    unsigned char *eb = read_file(ep, &en);

    if(zb && eb) {
      mem_zip_file mf = { zb, zn };
      rar_stream_req req;
      int rc;
      size_t on = 0;

      memset(&info, 0, sizeof(info));
      CHECK(zip_scan_pkg(mem_zip_rd, &mf, (long long)zn, &info, reason,
                         sizeof(reason)) == RAR_SCAN_FOUND,
            "early_stop.zip 找到第一个 pkg");
      snprintf(outp, sizeof(outp), "%s/%s", work, info.pkg_name);
      remove(outp);
      reset_mocks(zb, zn);
      setup_zip_req(&req, &info, (long long)zn, work, 304, NULL, NULL);
      rc = zip_stream_run(&req, reason, sizeof(reason));
      {
        unsigned char *ob = file_exists(outp) ? read_file(outp, &on) : NULL;
        int same = ob && on == en && memcmp(ob, eb, en) == 0;

        free(ob);
        CHECK(rc == RAR_RUN_OK && same &&
              (long long)info.data_off + info.pack_size < (long long)zn - (20LL << 20),
              "early_stop.zip 解压出的 pkg 与后续无关文件内容一致");
      }
      CHECK(g_mock_sent < info.data_off + info.pack_size + (18LL << 20) &&
            g_mock_sent < (long long)zn - (20LL << 20),
            "解压完成后提前停止网络下载（实际拉 %lld，ZIP 共 %lld 字节）",
            g_mock_sent, (long long)zn);
      remove(outp);
    }
    free(zb);
    free(eb);
  }

  /* 48 MiB 不可压缩数据（压缩流 >16 MiB 环形缓冲容量）→ 反压阻塞与恢复 */
  {
    size_t zn = 0, en = 0;
    snprintf(zp, sizeof(zp), "%s/incomp.zip", zdir);
    snprintf(ep, sizeof(ep), "%s/incomp.pkg", zdir);
    unsigned char *zb = read_file(zp, &zn);
    unsigned char *eb = read_file(ep, &en);

    if(zb && eb) {
      mem_zip_file mf = { zb, zn };
      rar_stream_req req;
      int rc;
      size_t on = 0;

      memset(&info, 0, sizeof(info));
      CHECK(zip_scan_pkg(mem_zip_rd, &mf, (long long)zn, &info, reason,
                         sizeof(reason)) == RAR_SCAN_FOUND &&
            info.pack_size > (16LL << 20),
            "incomp.zip 压缩流 >16 MiB（%lld 字节）", info.pack_size);
      snprintf(outp, sizeof(outp), "%s/%s", work, info.pkg_name);
      remove(outp);
      reset_mocks(zb, zn);
      g_chunk_max = 256 * 1024;
      setup_zip_req(&req, &info, (long long)zn, work, 305, NULL, NULL);
      rc = zip_stream_run(&req, reason, sizeof(reason));
      {
        unsigned char *ob = file_exists(outp) ? read_file(outp, &on) : NULL;
        int same = ob && on == en && memcmp(ob, eb, en) == 0;

        free(ob);
        CHECK(rc == RAR_RUN_OK && same && g_done_calls == 1 && g_abort_calls == 0,
              "48 MiB 反压场景流式解压逐字节一致 rc=%d", rc);
      }
      remove(outp);
    }
    free(zb);
    free(eb);
  }
}


/* 检查指定任务号没有遗留压缩缓存临时文件或解压临时 .part */
static int
no_stream_tmp_left(const char *work, int task_id) {
  char p[1200];

  snprintf(p, sizeof(p), "%s/.pandl-rseg-%d.tmp", work, task_id);
  if(file_exists(p)) {
    return 0;
  }
  snprintf(p, sizeof(p), "%s/.pandl-rarpkg-%d.part", work, task_id);
  if(file_exists(p)) {
    return 0;
  }
  return 1;
}

/* 计算内存字节 CRC32，与输出文件 CRC 对拍 */
static uint32_t
mem_crc32(const unsigned char *p, size_t n) {
  uint32_t c = 0xffffffffu;

  for(size_t i = 0; i < n; i++) {
    c ^= p[i];
    for(int k = 0; k < 8; k++) {
      c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
    }
  }
  return c ^ 0xffffffffu;
}

static void
run_multi_tests(const char *dir, const char *zdir, const char *base_work) {
  char work[900];
  char zp[1200], ep[1200], outp[1200];
  char reason[200];
  rar_pkg_info info;
  rar_stream_req req;

  snprintf(work, sizeof(work), "%s/multi_work", base_work);
  mkdir(work, 0777);
  printf("== 多连接压缩流与 RAR 起点回归 ==\n");

  /* 1) RAR 偏移回归：调用方误传非零 start_off/pack_bytes（0.17.1 真机 bug）时，
   *    rar_stream_run 也必须忽略它们、从 RAR 魔数（第 0 字节）起解析。 */
  {
    size_t n = 0;
    unsigned char *b = read_file((snprintf(zp, sizeof(zp), "%s/test_compressed_rar5.pkg", dir), zp), &n);

    memset(&info, 0, sizeof(info));
    long long noff = 0;
    if(b && rar_scan_at(b, n, 0, (long long)n, &info, &noff, reason, sizeof(reason), 0) == RAR_SCAN_FOUND) {
      for(int mode = 0; mode < 2; mode++) {
        int rc;
        size_t on = 0;
        unsigned char *ob;
        int tid = 710 + mode;

        snprintf(outp, sizeof(outp), "%s/%s", work, info.pkg_name);
        remove(outp);
        reset_mocks(b, n);
        memset(&req, 0, sizeof(req));
        req.url = "http://mock/rar";
        req.out_dir = work;
        req.method = info.method;
        req.rar_total = (long long)n;
        req.has_crc = info.has_crc;
        req.expected_crc = info.crc32;
        req.pkg_size = info.pkg_size;
        req.pkg_name = info.pkg_name;
        req.start_off = info.data_off > 0 ? info.data_off : 85;
        req.pack_bytes = info.pack_size > 0 ? info.pack_size : 123;
        req.net_conns = mode == 0 ? 1 : 4;
        req.net_fetch_off = 0;
        req.net_fetch_bytes = (long long)n;
        req.task_id = tid;
        req.read_ms = 10000;
        rc = rar_stream_run(&req, reason, sizeof(reason));
        ob = file_exists(outp) ? read_file(outp, &on) : NULL;
        CHECK(rc == RAR_RUN_OK && ob && on == (size_t)info.pkg_size &&
              info.pkg_size > 0 &&
              mem_crc32(ob, on) == info.crc32,
              "RAR 忽略污染 start_off mode=%d rc=%d err=%s", mode, rc, reason);
        free(ob);
        CHECK(g_done_calls == 1 && g_abort_calls == 0 &&
              no_stream_tmp_left(work, tid),
              "RAR start_off 回归 mode=%d 钩子与临时文件清理", mode);
        remove(outp);
      }
    } else {
      CHECK(0, "读取 test_compressed_rar5.pkg 样本失败 reason=%s", reason);
    }
    free(b);
  }

  /* 2) 合成 60 MB RAR5（前 20 MiB stored pkg + 后 40 MiB 无关 tail.bin）：
   *    多连接 4 线程跨 16 MiB 分块拉流，目标 pkg 解完后必须提前停网。 */
  {
    size_t n = 0, en = 0;
    unsigned char *b = read_file((snprintf(zp, sizeof(zp), "%s/big_multi.rar", dir), zp), &n);
    unsigned char *eb = read_file((snprintf(ep, sizeof(ep), "%s/big_multi.pkg", dir), ep), &en);

    memset(&info, 0, sizeof(info));
    long long noff = 0;
    if(b && eb && rar_scan_at(b, n, 0, (long long)n, &info, &noff, reason, sizeof(reason), 0) == RAR_SCAN_FOUND) {
      int rc;
      size_t on = 0;
      unsigned char *ob;
      long long sent;

      CHECK(info.pkg_size == (long long)en && n > 50LL * 1024 * 1024 &&
            strcmp(info.pkg_name, "biginner.pkg") == 0,
            "big_multi.rar 预扫描到第一个内嵌 pkg（%s，%lld 字节）",
            info.pkg_name, info.pkg_size);
      snprintf(outp, sizeof(outp), "%s/%s", work, info.pkg_name);
      remove(outp);
      reset_mocks(b, n);
      g_chunk_max = 256 * 1024;
      /* 限速到单连接约 32 MB/s，2 个 worker 拉 4 个分块时解压端远早于尾部完成 */
      __atomic_store_n(&g_sleep_us, 8000, __ATOMIC_RELAXED);
      memset(&req, 0, sizeof(req));
      req.url = "http://mock/bigrar";
      req.out_dir = work;
      req.method = info.method;
      req.rar_total = (long long)n;
      req.has_crc = info.has_crc;
      req.expected_crc = info.crc32;
      req.pkg_size = info.pkg_size;
      req.pkg_name = info.pkg_name;
      req.net_conns = 2;
      req.net_fetch_off = 0;
      req.net_fetch_bytes = (long long)n;
      req.task_id = 720;
      req.read_ms = 10000;
      rc = rar_stream_run(&req, reason, sizeof(reason));
      ob = file_exists(outp) ? read_file(outp, &on) : NULL;
      CHECK(rc == RAR_RUN_OK && ob && on == en && memcmp(ob, eb, en) == 0,
            "60 MB RAR5 多连接解压逐字节一致 rc=%d err=%s", rc, reason);
      free(ob);
      sent = __atomic_load_n(&g_mock_sent, __ATOMIC_RELAXED);
      CHECK(sent < (long long)n - (20LL << 20),
            "RAR 多连接尾部提前停止生效（拉流 %lld / 整包 %lld，Range 请求 %lld 次）",
            sent, (long long)n, __atomic_load_n(&g_range_reqs, __ATOMIC_RELAXED));
      CHECK(no_stream_tmp_left(work, 720), "RAR 多连接提前停止后无临时文件残留");
      remove(outp);
    } else {
      CHECK(0, "读取 big_multi.rar 样本失败 reason=%s", reason);
    }
    free(b);
    free(eb);
  }

  /* 3) ZIP 多连接：incomp.zip 压缩流 ~50 MB（4 个 16 MiB 分块），让第 0 块晚到
   *    300ms 使后续分块乱序先落盘，检验连续前缀拼接正确性。 */
  {
    size_t zn = 0, en = 0;
    unsigned char *zb = read_file((snprintf(zp, sizeof(zp), "%s/incomp.zip", zdir), zp), &zn);
    unsigned char *eb = read_file((snprintf(ep, sizeof(ep), "%s/incomp.pkg", zdir), ep), &en);

    if(zb && eb && zip_scan_pkg(mem_zip_rd, &(mem_zip_file){ zb, zn }, (long long)zn, &info, reason, sizeof(reason)) == RAR_SCAN_FOUND) {
      volatile int pause = 0, cancel = 0;
      int rc;
      size_t on = 0;
      unsigned char *ob;

      /* 3a. 乱序到达但结果逐字节一致 */
      snprintf(outp, sizeof(outp), "%s/%s", work, info.pkg_name);
      remove(outp);
      reset_mocks(zb, zn);
      g_chunk_max = 128 * 1024;
      g_slow_from = info.data_off; /* 第 0 个分块（从 data_off 起）延迟 300ms */
      g_slow_ms = 300;
      setup_zip_req(&req, &info, (long long)zn, work, 730, NULL, NULL);
      req.net_conns = 4;
      req.net_fetch_off = info.data_off;
      req.net_fetch_bytes = info.pack_size;
      rc = zip_stream_run(&req, reason, sizeof(reason));
      ob = file_exists(outp) ? read_file(outp, &on) : NULL;
      CHECK(rc == RAR_RUN_OK && ob && on == en && memcmp(ob, eb, en) == 0,
            "多连接乱序分块解压逐字节一致 rc=%d err=%s", rc, reason);
      free(ob);
      CHECK(__atomic_load_n(&g_range_reqs, __ATOMIC_RELAXED) >= 4 &&
            g_done_calls == 1 && g_abort_calls == 0 && no_stream_tmp_left(work, 730),
            "多连接分段 Range 次数与钩子/清理正确");
      remove(outp);

      /* 3b. 多连接网络中途断网 → RAR_RUN_NET，abort 钩子调用、临时文件清干净 */
      reset_mocks(zb, zn);
      g_chunk_max = 256 * 1024;
      g_fail_at = 12 * 1024 * 1024;
      setup_zip_req(&req, &info, (long long)zn, work, 731, NULL, NULL);
      req.net_conns = 4;
      req.net_fetch_off = info.data_off;
      req.net_fetch_bytes = info.pack_size;
      rc = zip_stream_run(&req, reason, sizeof(reason));
      CHECK(rc == RAR_RUN_NET && g_done_calls == 0 && g_abort_calls == 1 &&
            !file_exists(outp) && no_stream_tmp_left(work, 731),
            "多连接断网失败归类 NET 并完整清理 rc=%d err=%s", rc, reason);

      /* 3c. 多连接暂停 → RAR_RUN_PAUSED（pause 优先于 cancel） */
      reset_mocks(zb, zn);
      g_chunk_max = 256 * 1024;
      g_pause_at = 8 * 1024 * 1024;
      g_cur_pause = &pause;
      g_cur_cancel = &cancel;
      setup_zip_req(&req, &info, (long long)zn, work, 732, &cancel, &pause);
      req.net_conns = 4;
      req.net_fetch_off = info.data_off;
      req.net_fetch_bytes = info.pack_size;
      rc = zip_stream_run(&req, reason, sizeof(reason));
      CHECK(rc == RAR_RUN_PAUSED && g_done_calls == 0 && g_abort_calls == 1 &&
            !file_exists(outp) && no_stream_tmp_left(work, 732),
            "多连接暂停归类 PAUSED 并清理 rc=%d err=%s", rc, reason);
      reset_mocks(NULL, 0);

      /* 3d. 服务端忽略 Range 返回 200 全文 → 必须拒绝并归类 NET */
      reset_mocks(zb, zn);
      g_ignore_range = 1;
      g_chunk_max = 1024 * 1024;
      setup_zip_req(&req, &info, (long long)zn, work, 733, NULL, NULL);
      req.net_conns = 4;
      req.net_fetch_off = info.data_off;
      req.net_fetch_bytes = info.pack_size;
      rc = zip_stream_run(&req, reason, sizeof(reason));
      CHECK(rc == RAR_RUN_NET && g_done_calls == 0 && no_stream_tmp_left(work, 733),
            "多连接拒绝非 206 响应 rc=%d err=%s", rc, reason);
    } else {
      CHECK(0, "读取 incomp.zip / incomp.pkg 样本失败");
    }
    free(zb);
    free(eb);
  }

  rar_stream_set_test_hooks(NULL, NULL);
}

static int
file_equals_bytes(const char *path, const unsigned char *exp, size_t n) {
  size_t got = 0;
  unsigned char *b = read_file(path, &got);
  int same = b && got == n && memcmp(b, exp, n) == 0;

  free(b);
  return same;
}

static int
file_matches_seq(const char *path, int mul, int add, size_t n) {
  size_t got = 0;
  unsigned char *b = read_file(path, &got);
  size_t i;
  int ok;

  if(!b || got != n) {
    free(b);
    return 0;
  }
  ok = 1;
  for(i = 0; i < n; i++) {
    if(b[i] != (unsigned char)((i * (size_t)mul + (size_t)add) & 0xff)) {
      ok = 0;
      break;
    }
  }
  free(b);
  return ok;
}

static int
file_matches_text(const char *path, const char *unit, size_t times) {
  size_t got = 0;
  unsigned char *b = read_file(path, &got);
  size_t ulen = strlen(unit);
  size_t i;
  int ok;

  if(!b || got != ulen * times) {
    free(b);
    return 0;
  }
  ok = 1;
  for(i = 0; i < times; i++) {
    if(memcmp(b + i * ulen, unit, ulen) != 0) {
      ok = 0;
      break;
    }
  }
  free(b);
  return ok;
}

/* 0.17.3「下载完成后安装」压缩包流程：全包挑选最大 pkg、全量解压（保留目录
 * 结构）与本地完整压缩包解压（先下载再解压回退）。 */
static void
run_after_install_tests(const char *dir, const char *zdir, const char *base_work) {
  char zw[1100], rw[1100];
  char zp[1200], rp[1200], ep[1200], outp[1200], tmpp[1200];
  char reason[240];
  rar_pkg_info info;
  rar_stream_req req;
  size_t bn = 0;
  unsigned char *bb;
  int rc;

  snprintf(zw, sizeof(zw), "%s/after_zip_work", base_work);
  snprintf(rw, sizeof(rw), "%s/after_rar_work", base_work);
  mkdir(zw, 0777);
  mkdir(rw, 0777);
  printf("== 下载完成后安装·压缩包（0.17.3） ==\n");

  /* ---------- ZIP：全包挑最大 pkg + 全量解压 ---------- */
  snprintf(zp, sizeof(zp), "%s/multi_pkg.zip", zdir);
  snprintf(ep, sizeof(ep), "%s/multi_big.pkg", zdir);
  bb = read_file(ep, &bn);
  {
    size_t zn = 0;
    unsigned char *zb = read_file(zp, &zn);

    if(zb && bb) {
      mem_zip_file mf = { zb, zn };
      zip_arc_entry *ents = NULL;
      int ec = 0;
      int max_off;
      long long max_end = 0;

      memset(&info, 0, sizeof(info));
      reason[0] = 0;
      CHECK(zip_pick_pkg(mem_zip_rd, &mf, (long long)zn, &info, &ents, &ec,
                         reason, sizeof(reason)) == RAR_PICK_OK,
            "multi_pkg.zip 挑最大 pkg 返回 OK：%s", reason);
      CHECK(strcmp(info.pkg_name, "big.pkg") == 0 &&
            strcmp(info.pkg_rel, "sub/big.pkg") == 0 &&
            info.pkg_size == (long long)bn && info.method == 8 &&
            info.has_crc == 1 && info.crc32 == crc32_calc(bb, bn),
            "multi_pkg.zip 选中最大的 sub/big.pkg（name=%s rel=%s size=%lld method=%d）",
            info.pkg_name, info.pkg_rel, info.pkg_size, info.method);
      CHECK(ec == 4, "multi_pkg.zip 条目表含 4 项（实得 %d）", ec);
      for(max_off = 0; max_off < ec; max_off++) {
        CHECK(ents != NULL && ents[max_off].data_off >= 0,
              "条目表第 %d 项可访问", max_off);
        if(ents && !ents[max_off].is_dir &&
           ents[max_off].data_off + ents[max_off].pack_size > max_end) {
          max_end = ents[max_off].data_off + ents[max_off].pack_size;
        }
      }

      /* 全量流式解压：所有条目落到 out_dir（保留相对目录）且不调用安装钩子 */
      remove(out_path_for(zw, "readme.txt"));
      remove(out_path_for(zw, "first.pkg"));
      remove(out_path_for(zw, "sub/mid.pkg"));
      remove(out_path_for(zw, "sub/big.pkg"));
      remove(out_path_for(zw, ".pandl-rarpkg-501.part"));
      reset_mocks(zb, zn);
      g_chunk_max = 4096;
      memset(&req, 0, sizeof(req));
      setup_zip_req(&req, &info, (long long)zn, zw, 501, NULL, NULL);
      req.extract_only = 1;
      req.extract_all = 1;
      req.zip_entries = ents;
      req.zip_entry_count = ec;
      req.pkg_rel = info.pkg_rel;
      rc = zip_stream_run(&req, reason, sizeof(reason));
      CHECK(rc == RAR_RUN_OK && g_begin_calls == 0 && g_mark_calls == 0 &&
            g_done_calls == 0 && g_abort_calls == 0,
            "ZIP 全量 extract_all 成功且不调用安装钩子 rc=%d begin=%d mark=%d done=%d abort=%d err=%s",
            rc, g_begin_calls, g_mark_calls, g_done_calls, g_abort_calls, reason);
      CHECK(file_matches_text(out_path_for(zw, "readme.txt"), "readme", 20) &&
            file_matches_seq(out_path_for(zw, "first.pkg"), 7, 3, 1000) &&
            file_matches_seq(out_path_for(zw, "sub/mid.pkg"), 13, 5, 8000) &&
            file_equals_bytes(out_path_for(zw, "sub/big.pkg"), bb, bn),
            "ZIP 全量解压连同小 pkg 与普通文件一并解出且内容正确");
      CHECK(!file_exists(out_path_for(zw, ".pandl-rarpkg-501.part")) &&
            !file_exists(out_path_for(zw, "sub/.pandl-rarpkg-501.part")),
            "ZIP 全量解压无临时 .part 残留");
      CHECK(g_first_range_from == 0 && max_end > 0 &&
            g_first_range_end == max_end - 1,
            "ZIP 全量解压从文件头顺序拉取到最后一个条目末尾 from=%lld to=%lld 期望 0..%lld",
            g_first_range_from, g_first_range_end, max_end - 1);
      free(ents);
      free(zb);
    } else {
      CHECK(0, "读取 multi_pkg.zip / multi_big.pkg 失败");
    }
  }

  /* ZIP pick 判定：无 pkg / 加密 / 不支持方法 / 垃圾数据 */
  {
    struct { const char *name; int want_rc; int want_enc; int want_method; } cases[] = {
      { "nopkg.zip", RAR_PICK_NOPKG, 0, 0 },
      { "encrypted_flag.zip", RAR_PICK_OK, 1, 8 },
      { "method12.zip", RAR_PICK_OK, 0, 12 },
    };
    size_t k;

    for(k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
      size_t zn = 0;
      char zp2[1200];
      unsigned char *zb;

      snprintf(zp2, sizeof(zp2), "%s/%s", zdir, cases[k].name);
      zb = read_file(zp2, &zn);
      if(zb) {
        mem_zip_file mf = { zb, zn };

        memset(&info, 0, sizeof(info));
        reason[0] = 0;
        rc = zip_pick_pkg(mem_zip_rd, &mf, (long long)zn, &info, NULL,
                          NULL, reason, sizeof(reason));
        CHECK(rc == cases[k].want_rc && info.encrypted == cases[k].want_enc &&
              info.method == cases[k].want_method &&
              (rc == RAR_PICK_OK || reason[0] != 0),
              "zip_pick_pkg(%s) rc=%d enc=%d method=%d reason=%s",
              cases[k].name, rc, info.encrypted, info.method, reason);
      } else {
        CHECK(0, "读取 %s 失败", cases[k].name);
      }
      free(zb);
    }
    {
      unsigned char junk[100];
      mem_zip_file mf = { junk, sizeof(junk) };

      memset(junk, 0x5A, sizeof(junk));
      memset(&info, 0, sizeof(info));
      reason[0] = 0;
      CHECK(zip_pick_pkg(mem_zip_rd, &mf, (long long)sizeof(junk), &info, NULL,
                         NULL, reason, sizeof(reason)) == RAR_PICK_ERR && reason[0] != 0,
            "zip_pick_pkg 对损坏数据返回 ERR：%s", reason);
    }
  }

  /* ZIP 存储模式 extract_only 同样不调用安装钩子 */
  {
    size_t zn = 0;
    char zp2[1200], sp[1200];
    unsigned char *zb = NULL;

    snprintf(zp2, sizeof(zp2), "%s/stored.zip", zdir);
    snprintf(sp, sizeof(sp), "%s/stored.pkg", zdir);
    zb = read_file(zp2, &zn);
    if(zb) {
      mem_zip_file mf = { zb, zn };
      size_t en = 0;
      unsigned char *eb = read_file(sp, &en);

      memset(&info, 0, sizeof(info));
      CHECK(zip_pick_pkg(mem_zip_rd, &mf, (long long)zn, &info, NULL, NULL,
                         reason, sizeof(reason)) == RAR_PICK_OK &&
            info.method == 0,
            "stored.zip zip_pick_pkg OK/method=0");
      snprintf(outp, sizeof(outp), "%s/%s", zw, info.pkg_name);
      remove(outp);
      reset_mocks(zb, zn);
      setup_zip_req(&req, &info, (long long)zn, zw, 502, NULL, NULL);
      req.extract_only = 1;
      rc = zip_stream_run(&req, reason, sizeof(reason));
      CHECK(rc == RAR_RUN_OK && g_begin_calls == 0 && g_mark_calls == 0 &&
            g_done_calls == 0 && g_abort_calls == 0 &&
            eb && file_equals_bytes(outp, eb, en),
            "ZIP 存储模式 extract_only 产物正确且无安装钩子 rc=%d", rc);
      free(eb);
      free(zb);
    } else {
      CHECK(0, "读取 stored.zip 失败");
    }
  }

  /* ZIP 本地完整压缩包解压（先下载再解压回退）：全部文件一并解出 */
  {
    char out_name[256];
    long long out_size = 0;
    char aerr[240];

    remove(out_path_for(zw, "readme.txt"));
    remove(out_path_for(zw, "first.pkg"));
    remove(out_path_for(zw, "sub/mid.pkg"));
    remove(out_path_for(zw, "sub/big.pkg"));
    remove(out_path_for(zw, ".pandl-rarpkg-511.part"));
    remove(out_path_for(zw, "sub/.pandl-rarpkg-511.part"));
    out_name[0] = 0;
    aerr[0] = 0;
    rc = zip_extract_local(zp, zw, 511, out_name, sizeof(out_name), &out_size,
                           aerr, sizeof(aerr));
    CHECK(rc == RAR_RUN_OK && strcmp(out_name, "sub/big.pkg") == 0 &&
          out_size == (long long)bn && bb &&
          file_equals_bytes(out_path_for(zw, "sub/big.pkg"), bb, bn) &&
          file_matches_text(out_path_for(zw, "readme.txt"), "readme", 20) &&
          file_matches_seq(out_path_for(zw, "first.pkg"), 7, 3, 1000) &&
          file_matches_seq(out_path_for(zw, "sub/mid.pkg"), 13, 5, 8000) &&
          !file_exists(out_path_for(zw, ".pandl-rarpkg-511.part")) &&
          !file_exists(out_path_for(zw, "sub/.pandl-rarpkg-511.part")) &&
          file_exists(zp),
          "zip_extract_local 解出全部文件（含小 pkg/说明，保留目录）并保留原包 rc=%d name=%s size=%lld err=%s",
          rc, out_name, out_size, aerr);

    snprintf(zp, sizeof(zp), "%s/nopkg.zip", zdir);
    aerr[0] = 0;
    rc = zip_extract_local(zp, zw, 512, out_name, sizeof(out_name), &out_size,
                           aerr, sizeof(aerr));
    CHECK(rc == RAR_RUN_NOPKG && strstr(aerr, "无pkg"),
          "zip_extract_local 无 pkg 返回 NOPKG：rc=%d err=%s", rc, aerr);

    snprintf(zp, sizeof(zp), "%s/badcrc.zip", zdir);
    snprintf(outp, sizeof(outp), "%s/game.pkg", zw);
    snprintf(tmpp, sizeof(tmpp), "%s/.pandl-rarpkg-513.part", zw);
    remove(outp);
    remove(tmpp);
    aerr[0] = 0;
    rc = zip_extract_local(zp, zw, 513, out_name, sizeof(out_name), &out_size,
                           aerr, sizeof(aerr));
    CHECK(rc != RAR_RUN_OK && rc != RAR_RUN_NOPKG && !file_exists(outp) &&
          !file_exists(tmpp),
          "zip_extract_local 坏 CRC 拒绝且无残留 rc=%d err=%s", rc, aerr);

    snprintf(zp, sizeof(zp), "%s/encrypted_flag.zip", zdir);
    aerr[0] = 0;
    rc = zip_extract_local(zp, zw, 514, out_name, sizeof(out_name), &out_size,
                           aerr, sizeof(aerr));
    CHECK(rc == RAR_RUN_FORMAT && strstr(aerr, "加密"),
          "zip_extract_local 加密 pkg 明确拒绝 rc=%d err=%s", rc, aerr);
  }

  /* ZIP 路径穿越条目（../evil.pkg、sub/../../escape.txt）被忽略，不落盘 */
  {
    size_t zn = 0, en = 0;
    char evp[1200], okp[1200];
    unsigned char *zb;
    unsigned char *eb;
    zip_arc_entry *ents = NULL;
    int ec = 0;
    char out_name[256];
    long long out_size = 0;
    char aerr[240];

    snprintf(evp, sizeof(evp), "%s/evil_path.zip", zdir);
    snprintf(okp, sizeof(okp), "%s/evil_ok.pkg", zdir);
    zb = read_file(evp, &zn);
    eb = read_file(okp, &en);
    if(zb && eb) {
      mem_zip_file mf = { zb, zn };

      remove(out_path_for(zw, "ok.pkg"));
      remove(out_path_for(base_work, "evil.pkg"));
      remove(out_path_for(base_work, "escape.txt"));
      memset(&info, 0, sizeof(info));
      reason[0] = 0;
      rc = zip_pick_pkg(mem_zip_rd, &mf, (long long)zn, &info, &ents, &ec,
                        reason, sizeof(reason));
      CHECK(rc == RAR_PICK_OK && strcmp(info.pkg_name, "ok.pkg") == 0 &&
            strcmp(info.pkg_rel, "ok.pkg") == 0 && ec == 1 &&
            ents && strcmp(ents[0].rel, "ok.pkg") == 0,
            "zip_pick_pkg 忽略路径穿越条目只留 ok.pkg（rc=%d ec=%d rel=%s）",
            rc, ec, info.pkg_rel);
      free(ents);
      ents = NULL;
      out_name[0] = 0;
      aerr[0] = 0;
      rc = zip_extract_local(evp, zw, 515, out_name, sizeof(out_name),
                             &out_size, aerr, sizeof(aerr));
      CHECK(rc == RAR_RUN_OK && strcmp(out_name, "ok.pkg") == 0 &&
            file_equals_bytes(out_path_for(zw, "ok.pkg"), eb, en) &&
            !file_exists(out_path_for(base_work, "evil.pkg")) &&
            !file_exists(out_path_for(base_work, "escape.txt")),
            "zip_extract_local 不把 ../ 条目写到目录外（rc=%d name=%s err=%s）",
            rc, out_name, aerr);
    } else {
      CHECK(0, "读取 evil_path.zip / evil_ok.pkg 失败");
    }
    free(zb);
    free(eb);
  }

  /* ---------- RAR：全包挑最大 pkg（跳过更小的前置 pkg / 目录项 / 普通文件） ---------- */
  snprintf(rp, sizeof(rp), "%s/multi_pkg.rar", dir);
  {
    size_t rn = 0;
    unsigned char *rb = read_file(rp, &rn);

    if(rb) {
      mem_zip_file mf = { rb, rn };

      memset(&info, 0, sizeof(info));
      reason[0] = 0;
      rc = rar_pick_pkg(mem_zip_rd, &mf, (long long)rn, &info, reason,
                        sizeof(reason));
      CHECK(rc == RAR_PICK_OK && strcmp(info.pkg_name, "big.pkg") == 0 &&
            strcmp(info.pkg_rel, "sub/big.pkg") == 0 &&
            info.pkg_size == (long long)bn && info.method == 0 &&
            info.has_crc == 1 && info.crc32 == crc32_calc(bb, bn) &&
            info.all_unp_size >= info.pkg_size,
            "rar_pick_pkg 选中最大 sub/big.pkg（rc=%d name=%s rel=%s size=%lld all=%lld err=%s）",
            rc, info.pkg_name, info.pkg_rel, info.pkg_size,
            info.all_unp_size, reason);

      /* extract_only 流式解压：按目标名跳过前面的 small/mid pkg */
      snprintf(outp, sizeof(outp), "%s/%s", rw, info.pkg_name);
      snprintf(tmpp, sizeof(tmpp), "%s/.pandl-rarpkg-521.part", rw);
      remove(outp);
      remove(tmpp);
      reset_mocks(rb, rn);
      g_chunk_max = 1024;
      memset(&req, 0, sizeof(req));
      req.url = "http://mock/rar";
      req.out_dir = rw;
      req.rar_total = (long long)rn;
      req.method = info.method;
      req.has_crc = info.has_crc;
      req.expected_crc = info.crc32;
      req.pkg_size = info.pkg_size;
      req.pkg_name = info.pkg_name;
      req.task_id = 521;
      req.read_ms = 5000;
      req.extract_only = 1;
      rc = rar_stream_run(&req, reason, sizeof(reason));
      CHECK(rc == RAR_RUN_OK && g_begin_calls == 0 && g_mark_calls == 0 &&
            g_done_calls == 0 && g_abort_calls == 0 && bb &&
            file_equals_bytes(outp, bb, bn) && !file_exists(tmpp),
            "RAR extract_only 解出最大 big.pkg 且不调用安装钩子 rc=%d begin=%d mark=%d done=%d abort=%d err=%s",
            rc, g_begin_calls, g_mark_calls, g_done_calls, g_abort_calls, reason);

      /* 全量流式解压：所有条目按相对目录落盘，目标仍为 sub/big.pkg */
      remove(out_path_for(rw, "big.pkg"));
      remove(out_path_for(rw, "small.pkg"));
      remove(out_path_for(rw, "dir/mid.pkg"));
      remove(out_path_for(rw, "notes.txt"));
      remove(out_path_for(rw, "sub/big.pkg"));
      remove(out_path_for(rw, ".pandl-rarpkg-522.part"));
      remove(out_path_for(rw, "sub/.pandl-rarpkg-522.part"));
      reset_mocks(rb, rn);
      g_chunk_max = 1024;
      memset(&req, 0, sizeof(req));
      req.url = "http://mock/rar";
      req.out_dir = rw;
      req.rar_total = (long long)rn;
      req.method = info.method;
      req.has_crc = info.has_crc;
      req.expected_crc = info.crc32;
      req.pkg_size = info.pkg_size;
      req.pkg_name = info.pkg_name;
      req.pkg_rel = info.pkg_rel;
      req.task_id = 522;
      req.read_ms = 5000;
      req.extract_only = 1;
      req.extract_all = 1;
      rc = rar_stream_run(&req, reason, sizeof(reason));
      CHECK(rc == RAR_RUN_OK && g_begin_calls == 0 && g_mark_calls == 0 &&
            g_done_calls == 0 && g_abort_calls == 0 && bb &&
            file_matches_seq(out_path_for(rw, "small.pkg"), 7, 3, 1000) &&
            file_matches_seq(out_path_for(rw, "dir/mid.pkg"), 13, 5, 8000) &&
            file_matches_text(out_path_for(rw, "notes.txt"), "notes", 50) &&
            file_equals_bytes(out_path_for(rw, "sub/big.pkg"), bb, bn) &&
            !file_exists(out_path_for(rw, "sub/.pandl-rarpkg-522.part")),
            "RAR 全量 extract_all 解出全部文件（保留目录）且不调用安装钩子 rc=%d err=%s",
            rc, reason);

      /* 本地完整 RAR 解压（全部文件一并解出） */
      remove(out_path_for(rw, "small.pkg"));
      remove(out_path_for(rw, "dir/mid.pkg"));
      remove(out_path_for(rw, "notes.txt"));
      remove(out_path_for(rw, "sub/big.pkg"));
      {
        char out_name[256];
        long long out_size = 0;
        char aerr[240];

        out_name[0] = 0;
        aerr[0] = 0;
        rc = rar_extract_local(rp, rw, 522, out_name, sizeof(out_name),
                               &out_size, aerr, sizeof(aerr));
        CHECK(rc == RAR_RUN_OK && strcmp(out_name, "sub/big.pkg") == 0 &&
              out_size == (long long)bn && bb &&
              file_equals_bytes(out_path_for(rw, "sub/big.pkg"), bb, bn) &&
              file_matches_seq(out_path_for(rw, "small.pkg"), 7, 3, 1000) &&
              file_matches_seq(out_path_for(rw, "dir/mid.pkg"), 13, 5, 8000) &&
              file_matches_text(out_path_for(rw, "notes.txt"), "notes", 50) &&
              !file_exists(out_path_for(rw, "sub/.pandl-rarpkg-522.part")) &&
              file_exists(rp),
              "rar_extract_local 解出全部文件（含小 pkg/说明，保留目录）并保留原包 rc=%d name=%s size=%lld err=%s",
              rc, out_name, out_size, aerr);

        /* 本地解压坏数据：翻转最大 pkg 数据区一字节，必须失败且不留产物 */
        {
          unsigned char *co = (unsigned char *)malloc(rn);
          char cpath[1200];
          size_t cn = 0;
          unsigned char *cback;

          if(co && info.data_off > 0 && info.data_off + info.pkg_size <= (long long)rn) {
            memcpy(co, rb, rn);
            co[info.data_off + info.pkg_size / 2] ^= 0xFF;
            snprintf(cpath, sizeof(cpath), "%s/corrupt_multi.rar", rw);
            {
              FILE *f = fopen(cpath, "wb");
              if(f) {
                fwrite(co, 1, rn, f);
                fclose(f);
              }
            }
            snprintf(outp, sizeof(outp), "%s/sub/big.pkg", rw);
            snprintf(tmpp, sizeof(tmpp), "%s/sub/.pandl-rarpkg-523.part", rw);
            remove(outp);
            remove(tmpp);
            aerr[0] = 0;
            rc = rar_extract_local(cpath, rw, 523, out_name, sizeof(out_name),
                                   &out_size, aerr, sizeof(aerr));
            cback = read_file(outp, &cn);
            free(cback);
            CHECK(rc != RAR_RUN_OK && rc != RAR_RUN_NOPKG && !file_exists(outp) &&
                  !file_exists(tmpp),
                  "rar_extract_local 目标数据损坏拒绝且无残留 rc=%d err=%s", rc, aerr);
            remove(cpath);
          }
          free(co);
        }

        /* 真实 Deflate/LZ 压缩 RAR5：解压结果 CRC 与大小核对 */
        {
          char cpath[1200];

          snprintf(cpath, sizeof(cpath), "%s/test_compressed_rar5.pkg", dir);
          snprintf(outp, sizeof(outp), "%s/test.pkg", rw);
          remove(outp);
          aerr[0] = 0;
          out_name[0] = 0;
          out_size = 0;
          rc = rar_extract_local(cpath, rw, 524, out_name, sizeof(out_name),
                                 &out_size, aerr, sizeof(aerr));
          {
            long long got = 0;
            uint32_t gcrc = 0;
            int ok = (file_crc(outp, &got, &gcrc) == 0);

            CHECK(rc == RAR_RUN_OK && strcmp(out_name, "test.pkg") == 0 &&
                  out_size == 1200 && ok && got == 1200 && gcrc == 2093641933u,
                  "rar_extract_local 解压真实压缩 RAR5 得到 test.pkg（size=%lld crc=%08x rc=%d err=%s）",
                  got, gcrc, rc, aerr);
          }

          /* 无 pkg / 大字典 / 加密本地解压的明确错误 */
          snprintf(cpath, sizeof(cpath), "%s/nopkg_rar5.rar", dir);
          aerr[0] = 0;
          rc = rar_extract_local(cpath, rw, 525, out_name, sizeof(out_name),
                                 &out_size, aerr, sizeof(aerr));
          CHECK(rc == RAR_RUN_NOPKG, "rar_extract_local 无 pkg 返回 NOPKG rc=%d err=%s",
                rc, aerr);

          snprintf(cpath, sizeof(cpath), "%s/big_dict.rar", dir);
          aerr[0] = 0;
          out_name[0] = 0;
          out_size = 0;
          rc = rar_extract_local(cpath, rw, 526, out_name, sizeof(out_name),
                                 &out_size, aerr, sizeof(aerr));
          CHECK(rc == RAR_RUN_OK && strcmp(out_name, "dict.pkg") == 0 &&
                out_size == 200 && !aerr[0],
                "rar_extract_local 128 MiB 字典 RAR5 可解出 dict.pkg（size=%lld rc=%d err=%s）",
                out_size, rc, aerr);

          snprintf(cpath, sizeof(cpath), "%s/dict4g.rar", dir);
          aerr[0] = 0;
          rc = rar_extract_local(cpath, rw, 527, out_name, sizeof(out_name),
                                 &out_size, aerr, sizeof(aerr));
          CHECK(rc == RAR_RUN_FORMAT && strstr(aerr, "字典"),
                "rar_extract_local 4 GiB 字典 RAR5 超上限拒绝 rc=%d err=%s", rc, aerr);

          snprintf(cpath, sizeof(cpath), "%s/syn_crypt_pkg_rar5.rar", dir);
          aerr[0] = 0;
          rc = rar_extract_local(cpath, rw, 527, out_name, sizeof(out_name),
                                 &out_size, aerr, sizeof(aerr));
          CHECK(rc == RAR_RUN_FORMAT && strstr(aerr, "加密"),
                "rar_extract_local 加密 pkg 明确拒绝 rc=%d err=%s", rc, aerr);
        }
      }

      free(rb);
    } else {
      CHECK(0, "读取 multi_pkg.rar 失败");
    }
  }

  /* RAR pick：无 pkg / 大字典 / 加密 / 分卷 / 垃圾 */
  {
    struct { const char *name; int want_rc; int want_dict; int want_enc; int want_unsup; } cases[] = {
      { "nopkg_rar5.rar", RAR_PICK_NOPKG, 0, 0, 0 },
      { "big_dict.rar", RAR_PICK_OK, 10, 0, 0 },
      { "dict4g.rar", RAR_PICK_OK, 15, 0, 1 },
      { "syn_crypt_pkg_rar5.rar", RAR_PICK_OK, 0, 1, 0 },
      { "syn_vol_rar5.rar", RAR_PICK_ERR, 0, 0, 0 },
    };
    size_t k;

    for(k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
      size_t rn = 0;
      char rp2[1200];
      unsigned char *rb;

      snprintf(rp2, sizeof(rp2), "%s/%s", dir, cases[k].name);
      rb = read_file(rp2, &rn);
      if(rb) {
        mem_zip_file mf = { rb, rn };

        memset(&info, 0, sizeof(info));
        reason[0] = 0;
        rc = rar_pick_pkg(mem_zip_rd, &mf, (long long)rn, &info, reason,
                          sizeof(reason));
        CHECK(rc == cases[k].want_rc && info.dict_shift == cases[k].want_dict &&
              info.encrypted == cases[k].want_enc &&
              (cases[k].want_unsup ? info.unsupported == 1 : 1),
              "rar_pick_pkg(%s) rc=%d dict=%d enc=%d unsup=%d err=%s",
              cases[k].name, rc, info.dict_shift, info.encrypted,
              info.unsupported, reason);
      } else {
        CHECK(0, "读取 %s 失败", cases[k].name);
      }
      free(rb);
    }
    {
      unsigned char junk[200];
      mem_zip_file mf = { junk, sizeof(junk) };

      memset(junk, 0x33, sizeof(junk));
      memset(&info, 0, sizeof(info));
      reason[0] = 0;
      CHECK(rar_pick_pkg(mem_zip_rd, &mf, (long long)sizeof(junk), &info, reason,
                         sizeof(reason)) == RAR_PICK_ERR && reason[0] != 0,
            "rar_pick_pkg 对垃圾数据返回 ERR：%s", reason);
    }

    /* 单条目扫描遇到大字典 pkg 直接拒绝并给出明确原因 */
    {
      size_t rn = 0;
      char bp[1200];
      unsigned char *rb;

      snprintf(bp, sizeof(bp), "%s/big_dict.rar", dir);
      rb = read_file(bp, &rn);
      if(rb) {
        long long noff = 0;

        reason[0] = 0;
        memset(&info, 0, sizeof(info));
        rc = rar_scan_at(rb, rn, 0, (long long)rn, &info, &noff, reason,
                         sizeof(reason), 0);
        CHECK(rc == RAR_SCAN_FOUND && info.dict_shift == 10 &&
              strstr(info.pkg_name, "dict.pkg"),
              "rar_scan_at 128 MiB 字典 pkg 可扫描：rc=%d dict=%d name=%s",
              rc, info.dict_shift, info.pkg_name);
        free(rb);
      }
    }

    /* 大字典 extract_only 也会失败（不被当成成功） */
    {
      size_t rn = 0;
      char bp[1200];
      unsigned char *rb;

      snprintf(bp, sizeof(bp), "%s/big_dict.rar", dir);
      rb = read_file(bp, &rn);
      if(rb) {
        mem_zip_file mf = { rb, rn };

        memset(&info, 0, sizeof(info));
        CHECK(rar_pick_pkg(mem_zip_rd, &mf, (long long)rn, &info, reason,
                           sizeof(reason)) == RAR_PICK_OK,
              "big_dict.rar pick OK（标记 unsupported 供上层暂停）");
        snprintf(outp, sizeof(outp), "%s/%s", rw, info.pkg_name);
        snprintf(tmpp, sizeof(tmpp), "%s/.pandl-rarpkg-528.part", rw);
        remove(outp);
        remove(tmpp);
        reset_mocks(rb, rn);
        memset(&req, 0, sizeof(req));
        req.url = "http://mock/rar";
        req.out_dir = rw;
        req.rar_total = (long long)rn;
        req.method = info.method;
        req.has_crc = info.has_crc;
        req.expected_crc = info.crc32;
        req.pkg_size = info.pkg_size;
        req.pkg_name = info.pkg_name;
        req.task_id = 528;
        req.read_ms = 5000;
        req.extract_only = 1;
        rc = rar_stream_run(&req, reason, sizeof(reason));
        CHECK(rc == RAR_RUN_OK && g_done_calls == 0 && g_begin_calls == 0 &&
              file_exists(outp) && !file_exists(tmpp),
              "128 MiB 字典 RAR extract_only 成功且不调安装钩子 rc=%d err=%s",
              rc, reason);
        free(rb);
      }
    }
  }

  /* 目标最大 pkg 在压缩包靠前、后面还有其它文件：安装目标解完后仍继续解出后续文件 */
  {
    size_t zn = 0, rn = 0;
    char zpath[1200], rpath[1200];
    unsigned char *zb, *rb;
    zip_arc_entry *ents = NULL;
    int ec = 0;

    snprintf(zpath, sizeof(zpath), "%s/after_target.zip", zdir);
    zb = read_file(zpath, &zn);
    if(zb) {
      mem_zip_file mf = { zb, zn };

      remove(out_path_for(zw, "big.pkg"));
      remove(out_path_for(zw, "small2.pkg"));
      remove(out_path_for(zw, "notes/after.txt"));
      memset(&info, 0, sizeof(info));
      reason[0] = 0;
      rc = zip_pick_pkg(mem_zip_rd, &mf, (long long)zn, &info, &ents, &ec,
                        reason, sizeof(reason));
      CHECK(rc == RAR_PICK_OK && strcmp(info.pkg_rel, "big.pkg") == 0 && ec == 3,
            "after_target.zip 最大 pkg 在首位且条目表 3 项（rc=%d ec=%d）", rc, ec);
      reset_mocks(zb, zn);
      g_chunk_max = 4096;
      memset(&req, 0, sizeof(req));
      setup_zip_req(&req, &info, (long long)zn, zw, 516, NULL, NULL);
      req.extract_only = 1;
      req.extract_all = 1;
      req.zip_entries = ents;
      req.zip_entry_count = ec;
      req.pkg_rel = info.pkg_rel;
      rc = zip_stream_run(&req, reason, sizeof(reason));
      CHECK(rc == RAR_RUN_OK &&
            file_matches_seq(out_path_for(zw, "big.pkg"), 31, 11, 30000) &&
            file_matches_seq(out_path_for(zw, "small2.pkg"), 7, 3, 1000) &&
            file_matches_text(out_path_for(zw, "notes/after.txt"),
                              "after-target-file", 40),
            "ZIP 流式全量解压在目标 pkg 之后继续解出后续文件 rc=%d err=%s",
            rc, reason);
      free(ents);
      ents = NULL;
      remove(out_path_for(zw, "big.pkg"));
      remove(out_path_for(zw, "small2.pkg"));
      remove(out_path_for(zw, "notes/after.txt"));
      {
        char on[256];
        long long os = 0;
        char ae[240];

        on[0] = 0;
        ae[0] = 0;
        rc = zip_extract_local(zpath, zw, 517, on, sizeof(on), &os, ae,
                               sizeof(ae));
        CHECK(rc == RAR_RUN_OK && strcmp(on, "big.pkg") == 0 &&
              file_matches_seq(out_path_for(zw, "big.pkg"), 31, 11, 30000) &&
              file_matches_seq(out_path_for(zw, "small2.pkg"), 7, 3, 1000) &&
              file_matches_text(out_path_for(zw, "notes/after.txt"),
                                "after-target-file", 40),
              "ZIP 本地全量解压在目标 pkg 之后继续解出后续文件 rc=%d err=%s",
              rc, ae);
      }
    } else {
      CHECK(0, "读取 after_target.zip 失败");
    }
    free(zb);

    snprintf(rpath, sizeof(rpath), "%s/after_target.rar", dir);
    rb = read_file(rpath, &rn);
    if(rb) {
      mem_zip_file mf = { rb, rn };

      remove(out_path_for(rw, "big.pkg"));
      remove(out_path_for(rw, "small2.pkg"));
      remove(out_path_for(rw, "notes/after.txt"));
      memset(&info, 0, sizeof(info));
      reason[0] = 0;
      rc = rar_pick_pkg(mem_zip_rd, &mf, (long long)rn, &info, reason,
                        sizeof(reason));
      CHECK(rc == RAR_PICK_OK && strcmp(info.pkg_rel, "big.pkg") == 0,
            "after_target.rar 最大 pkg 在首位（rc=%d rel=%s）", rc, info.pkg_rel);
      reset_mocks(rb, rn);
      memset(&req, 0, sizeof(req));
      req.url = "http://mock/rar";
      req.out_dir = rw;
      req.rar_total = (long long)rn;
      req.method = info.method;
      req.has_crc = info.has_crc;
      req.expected_crc = info.crc32;
      req.pkg_size = info.pkg_size;
      req.pkg_name = info.pkg_name;
      req.pkg_rel = info.pkg_rel;
      req.task_id = 531;
      req.read_ms = 5000;
      req.extract_only = 1;
      req.extract_all = 1;
      rc = rar_stream_run(&req, reason, sizeof(reason));
      CHECK(rc == RAR_RUN_OK &&
            file_matches_seq(out_path_for(rw, "big.pkg"), 31, 11, 30000) &&
            file_matches_seq(out_path_for(rw, "small2.pkg"), 7, 3, 1000) &&
            file_matches_text(out_path_for(rw, "notes/after.txt"),
                              "after-target-file", 40),
            "RAR 流式全量解压在目标 pkg 之后继续解出后续文件 rc=%d err=%s",
            rc, reason);
      remove(out_path_for(rw, "big.pkg"));
      remove(out_path_for(rw, "small2.pkg"));
      remove(out_path_for(rw, "notes/after.txt"));
      {
        char on[256];
        long long os = 0;
        char ae[240];

        on[0] = 0;
        ae[0] = 0;
        rc = rar_extract_local(rpath, rw, 532, on, sizeof(on), &os, ae,
                               sizeof(ae));
        CHECK(rc == RAR_RUN_OK && strcmp(on, "big.pkg") == 0 &&
              file_matches_seq(out_path_for(rw, "big.pkg"), 31, 11, 30000) &&
              file_matches_seq(out_path_for(rw, "small2.pkg"), 7, 3, 1000) &&
              file_matches_text(out_path_for(rw, "notes/after.txt"),
                                "after-target-file", 40),
              "RAR 本地全量解压在目标 pkg 之后继续解出后续文件 rc=%d err=%s",
              rc, ae);
      }
    } else {
      CHECK(0, "读取 after_target.rar 失败");
    }
    free(rb);
  }
  free(bb);
}

static uint32_t
t_be32(const unsigned char *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* 0.17.6 wfm-7zip-helper 线协议纯函数：帧头大端编码/解码与 EXTRACT payload
 * （固定头 + 密码 + 源/目标路径 + overwrite TLV 扩展）。 */
static void
run_wfm_helper_protocol_tests(void) {
  unsigned char hdr[WFM_FRAME_HEADER_SIZE];
  unsigned short type = 0;
  unsigned int psize = 0;
  unsigned long long rid = 0;
  unsigned char *p;
  unsigned int pn = 0;
  const char *src = "/data/homebrew/Pandownload/Game.zip";
  const char *dst = "/data/homebrew/Pandownload";
  const char *pw = "p@ss+w&=";
  size_t sl = strlen(src), dl = strlen(dst), pl = strlen(pw);
  size_t off;

  printf("== wfm-7zip-helper 协议纯函数 ==\n");
  wfm_frame_encode_header(hdr, 10, 12345u, 0x1122334455667788ULL);
  CHECK(memcmp(hdr, "W7HP", 4) == 0 && hdr[4] == 0 && hdr[5] == 10 &&
        hdr[6] == 0 && hdr[7] == 0 && hdr[8] == 0 && hdr[9] == 0 &&
        hdr[10] == 0x30 && hdr[11] == 0x39 && hdr[12] == 0x11 &&
        hdr[13] == 0x22 && hdr[14] == 0x33 && hdr[15] == 0x44 &&
        hdr[16] == 0x55 && hdr[17] == 0x66 && hdr[18] == 0x77 &&
        hdr[19] == 0x88,
        "帧头大端布局");
  CHECK(wfm_frame_decode_header(hdr, &type, &psize, &rid) == 0 &&
        type == 10 && psize == 12345u &&
        rid == 0x1122334455667788ULL,
        "帧头解码回原值 type=%u size=%u rid=%llu", type, psize, rid);
  hdr[0] = 'X';
  CHECK(wfm_frame_decode_header(hdr, &type, &psize, &rid) != 0,
        "错误魔数必须拒绝");

  p = wfm_build_extract_payload(src, dst, pw, 1, &pn);
  off = 16u + pl + 8u + sl + dl;
  CHECK(p != NULL && pn == off + 9u, "EXTRACT payload 长度 pn=%u want=%u",
        pn, (unsigned)(off + 9u));
  if(p) {
    CHECK(t_be32(p) == 0u && t_be32(p + 4) == (uint32_t)pl &&
          t_be32(p + 8) == 1u && t_be32(p + 12) == 0u,
          "EXTRACT 固定头 保留/密码长/条目数/保留");
    CHECK(pl == 8 && memcmp(p + 16, pw, pl) == 0, "密码字节原样");
    CHECK(t_be32(p + 16 + pl) == (uint32_t)sl &&
          t_be32(p + 16 + pl + 4) == (uint32_t)dl &&
          memcmp(p + 16 + pl + 8, src, sl) == 0 &&
          memcmp(p + 16 + pl + 8 + sl, dst, dl) == 0,
          "source/dest 长度与字节");
    CHECK(t_be32(p + off) == 1u && t_be32(p + off + 4) == 1u &&
          p[off + 8] == 1u, "overwrite TLV = 1");
    free(p);
  }
  p = wfm_build_extract_payload(src, dst, NULL, 0, &pn);
  off = 16u + 8u + sl + dl;
  CHECK(p != NULL && pn == off + 9u && t_be32(p + 4) == 0u &&
        t_be32(p + 16) == (uint32_t)sl &&
        t_be32(p + off) == 1u && t_be32(p + off + 4) == 1u &&
        p[off + 8] == 0u,
        "无密码 + overwrite=0");
  free(p);
  CHECK(wfm_build_extract_payload("", dst, "x", 0, &pn) == NULL &&
        pn == 0u, "空 source 拒绝");
  CHECK(wfm_build_extract_payload(src, "", "x", 0, &pn) == NULL &&
        pn == 0u, "空 dest 拒绝");
  CHECK(wfm_build_extract_payload(NULL, dst, NULL, 0, &pn) == NULL &&
        pn == 0u, "NULL source 拒绝");
}

typedef struct {
  const unsigned char *p;
  size_t n;
} split_mem_file;

static int
split_mem_rd(void *vctx, long long off, size_t len, unsigned char *dst) {
  split_mem_file *f = (split_mem_file *)vctx;

  if(!f || !f->p || off < 0 || (uint64_t)off > (uint64_t)f->n ||
     (uint64_t)len > (uint64_t)f->n - (uint64_t)off) {
    return -1;
  }
  memcpy(dst, f->p + off, len);
  return 0;
}

/* 0.17.9：分卷 RAR 下载前头部预检（rar_split_pick_pkg）纯扫描测试。
 * 样本由 gen_rar_fixtures.py 生成；真实加密文件名 fixture 来自官方集合。 */
static void
test_split_preflight(const char *dir) {
  char path[1100];
  char reason[220];
  size_t n = 0;
  unsigned char *b;
  rar_pkg_info info;
  split_mem_file mf;
  int rc;

  printf("== 分卷 RAR 下载前预检 ==\n");

  snprintf(path, sizeof(path), "%s/syn_volpkg_rar4.rar", dir);
  b = read_file(path, &n);
  CHECK(b != NULL, "分卷 RAR4 样本存在");
  if(b) {
    mf.p = b; mf.n = n;
    memset(&info, 0, sizeof(info));
    rc = rar_split_pick_pkg(split_mem_rd, &mf, (long long)n, &info, reason,
                            sizeof(reason));
    CHECK(rc == RAR_PICK_OK && strcmp(info.pkg_name, "a.pkg") == 0 &&
          info.split == 1 && info.encrypted == 0 && info.any_encrypted == 0,
          "RAR4 分卷卷头扫描 OK pkg=%s split=%d enc=%d rc=%d %s",
          info.pkg_name, info.split, info.encrypted, rc, reason);
    free(b);
  }

  snprintf(path, sizeof(path), "%s/syn_venc_rar4.rar", dir);
  b = read_file(path, &n);
  if(b) {
    mf.p = b; mf.n = n;
    memset(&info, 0, sizeof(info));
    rc = rar_split_pick_pkg(split_mem_rd, &mf, (long long)n, &info, reason,
                            sizeof(reason));
    CHECK(rc == RAR_PICK_OK && info.encrypted == 1 && info.any_encrypted == 1,
          "RAR4 加密条目识别 enc=%d any=%d rc=%d %s", info.encrypted,
          info.any_encrypted, rc, reason);
    free(b);
  }

  snprintf(path, sizeof(path), "%s/syn_vhdr_rar4.rar", dir);
  b = read_file(path, &n);
  if(b) {
    mf.p = b; mf.n = n;
    memset(&info, 0, sizeof(info));
    rc = rar_split_pick_pkg(split_mem_rd, &mf, (long long)n, &info, reason,
                            sizeof(reason));
    CHECK(rc == RAR_PICK_ERR && strstr(reason, "加密") != NULL,
          "RAR4 加密头/文件名识别：rc=%d %s", rc, reason);
    free(b);
  }

  snprintf(path, sizeof(path), "%s/syn_volpkg_rar5.rar", dir);
  b = read_file(path, &n);
  if(b) {
    mf.p = b; mf.n = n;
    memset(&info, 0, sizeof(info));
    rc = rar_split_pick_pkg(split_mem_rd, &mf, (long long)n, &info, reason,
                            sizeof(reason));
    CHECK(rc == RAR_PICK_OK && strcmp(info.pkg_name, "a.pkg") == 0 &&
          info.split == 1 && info.encrypted == 0 && info.any_encrypted == 0,
          "RAR5 分卷卷头扫描 OK pkg=%s split=%d enc=%d rc=%d %s",
          info.pkg_name, info.split, info.encrypted, rc, reason);
    free(b);
  }

  snprintf(path, sizeof(path), "%s/syn_venc_rar5.rar", dir);
  b = read_file(path, &n);
  if(b) {
    mf.p = b; mf.n = n;
    memset(&info, 0, sizeof(info));
    rc = rar_split_pick_pkg(split_mem_rd, &mf, (long long)n, &info, reason,
                            sizeof(reason));
    CHECK(rc == RAR_PICK_OK && strcmp(info.pkg_name, "enc.pkg") == 0 &&
          info.encrypted == 1 && info.any_encrypted == 1,
          "RAR5 分卷加密 EX_CRYPT 识别 pkg=%s enc=%d any=%d rc=%d %s",
          info.pkg_name, info.encrypted, info.any_encrypted, rc, reason);
    free(b);
  }

  snprintf(path, sizeof(path), "%s/test_read_format_rar5_encrypted_filenames.rar",
           dir);
  b = read_file(path, &n);
  if(b) {
    mf.p = b; mf.n = n;
    memset(&info, 0, sizeof(info));
    rc = rar_split_pick_pkg(split_mem_rd, &mf, (long long)n, &info, reason,
                            sizeof(reason));
    CHECK(rc == RAR_PICK_ERR && strstr(reason, "加密") != NULL,
          "RAR5 加密文件名头识别：rc=%d %s", rc, reason);
    free(b);
  }

  snprintf(path, sizeof(path), "%s/syn_split_rar5.rar", dir);
  b = read_file(path, &n);
  if(b) {
    mf.p = b; mf.n = n;
    memset(&info, 0, sizeof(info));
    rc = rar_split_pick_pkg(split_mem_rd, &mf, (long long)n, &info, reason,
                            sizeof(reason));
    CHECK(rc == RAR_PICK_OK && info.split == 1,
          "RAR5 跨卷分片在分卷预检下不再拒绝 split=%d rc=%d %s", info.split,
          rc, reason);
    free(b);
  }
}

int
main(int argc, char **argv) {
  const char *dir = argc > 1 ? argv[1] : "C:/Users/a1211/AppData/Local/Temp/rar_test_gen";
  char work[900];
  char path[1100];
  char err[256];
  char reason[200];
  rar_pkg_info info;
  rar_stream_req req;
  size_t n;
  unsigned char *b;
  int rc;

  setvbuf(stdout, NULL, _IONBF, 0);
  snprintf(work, sizeof(work), "%s/work", dir);
  mkdir(work, 0777);

  test_split_preflight(dir);
  printf("== RAR 头扫描 ==\n");
  memset(&info, 0, sizeof(info));
  CHECK(scan_whole(dir, "syn_stored_rar4.rar", &info, reason, sizeof(reason)) == RAR_SCAN_FOUND,
        "RAR4 stored 扫描 FOUND：%s", reason);
  CHECK(info.method == 0 && info.format == 4 && info.pkg_size == 262144 &&
        strcmp(info.pkg_name, "MyGame.pkg") == 0, "RAR4 stored 字段解析 name=%s method=%d size=%lld",
        info.pkg_name, info.method, info.pkg_size);

  snprintf(path, sizeof(path), "%s/syn_pkg_payload.bin", dir);
  b = read_file(path, &n);
  if(b) {
    uint32_t pcrc = crc32_calc(b, n);
    char bpath[1100];
    size_t bn = 0;
    unsigned char *bb;

    snprintf(bpath, sizeof(bpath), "%s/syn_stored_rar4.rar", dir);
    bb = read_file(bpath, &bn);
    CHECK(bb && info.data_off > 0 && info.data_off + info.pkg_size <= (long long)bn &&
          memcmp(bb + info.data_off, b, n) == 0, "RAR4 data_off 平移后字节精确对齐 pkg 原数据");
    free(bb);
    free(b);
    /* 顺便保存 pcrc 供 Path B 精确比对：重算一次即可 */
    CHECK(scan_windowed(dir, "syn_stored_rar4.rar", 64 * 1024, &info, reason, sizeof(reason)) == RAR_SCAN_FOUND &&
          strcmp(info.pkg_name, "MyGame.pkg") == 0, "RAR4 跨窗口跳读找到目标：%s", reason);
    snprintf(path, sizeof(path), "%s/syn_stored_rar4.rar", dir);
    b = read_file(path, &n);
    if(b) {
      run_ok_and_verify(work, dir, b, n, "MyGame.pkg", "MyGame.pkg", 262144, pcrc, 4093);
      free(b);
    }
  }

  CHECK(scan_whole(dir, "syn_vol_rar4.rar", &info, reason, sizeof(reason)) == RAR_SCAN_NO &&
        strstr(reason, "分卷") != NULL, "RAR4 分卷拒绝：%s", reason);
  CHECK(scan_whole(dir, "syn_split_rar4.rar", &info, reason, sizeof(reason)) == RAR_SCAN_NO,
        "RAR4 跨卷分片拒绝：%s", reason);
  CHECK(scan_whole(dir, "syn_m3_rar4.rar", &info, reason, sizeof(reason)) == RAR_SCAN_FOUND &&
        info.method == 3 && info.pack_size == 12345 && info.pkg_size == 999999,
        "RAR4 m3 头解析：method=%d pack=%lld unp=%lld", info.method, info.pack_size, info.pkg_size);

  CHECK(scan_whole(dir, "syn_stored_rar5.rar", &info, reason, sizeof(reason)) == RAR_SCAN_FOUND &&
        info.format == 5 && info.method == 0 && strcmp(info.pkg_name, "fake.fpkg") == 0,
        "RAR5 stored（带非 pkg 前序文件与 UTIME/CRC 字段）解析：%s name=%s", reason, info.pkg_name);
  CHECK(scan_windowed(dir, "syn_stored_rar5.rar", 128, &info, reason, sizeof(reason)) == RAR_SCAN_FOUND,
        "RAR5 小窗口（128B）跨块步进：%s", reason);
  CHECK(scan_whole(dir, "syn_crypt_pkg_rar5.rar", &info, reason, sizeof(reason)) == RAR_SCAN_FOUND &&
        info.encrypted == 1, "RAR5 EX_CRYPT extra 记录识别 encrypted=%d", info.encrypted);
  CHECK(scan_whole(dir, "syn_vol_rar5.rar", &info, reason, sizeof(reason)) == RAR_SCAN_NO &&
        strstr(reason, "分卷") != NULL, "RAR5 分卷拒绝：%s", reason);
  CHECK(scan_whole(dir, "syn_split_rar5.rar", &info, reason, sizeof(reason)) == RAR_SCAN_NO,
        "RAR5 HFL_SPLIT_AFTER 拒绝：%s", reason);

  snprintf(path, sizeof(path), "%s/test_read_format_rar5_encrypted_filenames.rar", dir);
  b = read_file(path, &n);
  CHECK(b != NULL, "加密文件名 fixture 存在");
  if(b) {
    long long noff = 0;
    rc = rar_scan_at(b, n, 0, (long long)n, &info, &noff, reason, sizeof(reason), 0);
    CHECK(rc == RAR_SCAN_NO, "RAR5 加密文件名头拒绝：%s", reason);
    free(b);
  }

  snprintf(path, sizeof(path), "%s/test_read_format_rar5_stored.rar", dir);
  b = read_file(path, &n);
  if(b) {
    long long noff = 0;
    CHECK(rar_scan_at(b, n, 0, (long long)n, &info, &noff, reason, sizeof(reason), 0) == RAR_SCAN_NO,
          "真实 RAR5 无 pkg 条目正确回 NO：%s", reason);
    free(b);
  }

  printf("== Path B 正常流式解压供数 ==\n");
  snprintf(path, sizeof(path), "%s/test_compressed_rar4.pkg", dir);
  b = read_file(path, &n);
  if(b) {
    long long esz = 0;
    uint32_t ecrc = (uint32_t)expect_pkg_crc(dir, "test_compressed_rar4.pkg", &esz);
    run_ok_and_verify(work, dir, b, n, "test.pkg", "test_compressed_rar4.pkg", esz, ecrc, 3);
    free(b);
  }

  snprintf(path, sizeof(path), "%s/test_compressed_rar5.pkg", dir);
  b = read_file(path, &n);
  if(b) {
    long long esz = 0;
    uint32_t ecrc = (uint32_t)expect_pkg_crc(dir, "test_compressed_rar5.pkg", &esz);
    run_ok_and_verify(work, dir, b, n, "test.pkg", "test_compressed_rar5.pkg", esz, ecrc, 1024);
    free(b);
  }

  snprintf(path, sizeof(path), "%s/test_lzss20m_rar4.pkg", dir);
  b = read_file(path, &n);
  if(b) {
    long long esz = 0;
    uint32_t ecrc = (uint32_t)expect_pkg_crc(dir, "test_lzss20m_rar4.pkg", &esz);
    run_ok_and_verify(work, dir, b, n, "multi_lzss_blocks_test.pkg", "test_lzss20m_rar4.pkg", esz, ecrc, 512);
    free(b);
  }

  printf("== 大 pkg 环形缓冲背压与尾部提前停止 ==\n");
  {
    const size_t PSZ = 48u * 1024u * 1024u;
    const size_t TAIL = 32u * 1024u * 1024u;
    unsigned char *buf;
    size_t off = 0, i;
    size_t hdr_len = 32 + 7;
    uint16_t hcrc;
    uint32_t crc;

    buf = (unsigned char *)malloc(7 + 13 + hdr_len + PSZ + 7 + TAIL);
    memcpy(buf, "Rar!\x1a\x07\x00", 7);
    off = 7;
    memset(buf + off, 0, 13);
    buf[off + 2] = 0x73; buf[off + 5] = 13;
    hcrc = (uint16_t)(crc32_calc(buf + off + 2, 11) & 0xffff);
    buf[off] = hcrc & 0xff; buf[off + 1] = hcrc >> 8;
    off += 13;

    memset(buf + off, 0, hdr_len);
    buf[off + 2] = 0x74;
    buf[off + 3] = 0x00; buf[off + 4] = 0x80;
    buf[off + 5] = (unsigned char)(hdr_len & 0xff);
    buf[off + 6] = (unsigned char)((hdr_len >> 8) & 0xff);
    {
      uint32_t ps = (uint32_t)PSZ;
      buf[off + 7] = ps & 0xff; buf[off + 8] = (ps >> 8) & 0xff;
      buf[off + 9] = (ps >> 16) & 0xff; buf[off + 10] = (ps >> 24) & 0xff;
      memcpy(buf + off + 11, buf + off + 7, 4);
    }
    buf[off + 15] = 3;
    for(i = 0; i < PSZ; i++) {
      buf[off + hdr_len + i] = (unsigned char)((i * 131u + 17u) ^ (i >> 9));
    }
    crc = crc32_calc(buf + off + hdr_len, PSZ);
    buf[off + 16] = crc & 0xff; buf[off + 17] = (crc >> 8) & 0xff;
    buf[off + 18] = (crc >> 16) & 0xff; buf[off + 19] = (crc >> 24) & 0xff;
    buf[off + 24] = 29; buf[off + 25] = 0x30;
    buf[off + 26] = 7;
    memcpy(buf + off + 32, "big.pkg", 7);
    hcrc = (uint16_t)(crc32_calc(buf + off + 2, hdr_len - 2) & 0xffff);
    buf[off] = hcrc & 0xff; buf[off + 1] = hcrc >> 8;
    off += hdr_len + PSZ;

    memset(buf + off, 0, 7);
    buf[off + 2] = 0x7b; buf[off + 5] = 7;
    hcrc = (uint16_t)(crc32_calc(buf + off + 2, 5) & 0xffff);
    buf[off] = hcrc & 0xff; buf[off + 1] = hcrc >> 8;
    off += 7;
    memset(buf + off, 0xA5, TAIL);
    off += TAIL;

    CHECK(scan_whole_bytes(buf, off, &info) && strcmp(info.pkg_name, "big.pkg") == 0,
          "大 RAR4 样本扫描");
    run_ok_and_verify(work, dir, buf, off, "big.pkg", "big.pkg", (long long)PSZ, crc, 2 * 1024 * 1024);
    CHECK(g_mock_sent < (long long)off - (long long)(8 * 1024 * 1024),
          "网络提前停止未拉完整个 RAR 尾部：sent=%lld total=%lld", g_mock_sent, (long long)off);
    free(buf);
  }

  printf("== Path B 异常与清理分支 ==\n");
  {
    char bigpath[1100];
    size_t bn = 0;
    unsigned char *bb;
    char outp[1200], tmpp[1200];
    snprintf(bigpath, sizeof(bigpath), "%s/test_lzss20m_rar4.pkg", dir);
    bb = read_file(bigpath, &bn);

    snprintf(outp, sizeof(outp), "%s/test_compressed_rar5.pkg", work);
    if(bb) {
      /* begin 被拒：用较小的 RAR5 样本测一次 */
      char r5p[1100];
      size_t r5n = 0;
      unsigned char *r5b;
      snprintf(r5p, sizeof(r5p), "%s/test_compressed_rar5.pkg", dir);
      r5b = read_file(r5p, &r5n);
      if(r5b) {
        reset_mocks(r5b, r5n);
        g_begin_fail = 1;
        remove(outp);
        memset(&req, 0, sizeof(req));
        req.url = "http://mock/rar"; req.out_dir = work; req.task_id = 78;
        rc = rar_stream_run(&req, err, sizeof(err));
        CHECK(rc == RAR_RUN_BEGIN && g_begin_calls == 1 && g_abort_calls == 0 &&
              g_done_calls == 0 && file_exists(outp) == 0,
              "begin 失败退回码与清理 rc=%d abort=%d", rc, g_abort_calls);
        free(r5b);
      }

      snprintf(tmpp, sizeof(tmpp), "%s/.pandl-rarpkg-78.part", work);

      /* 网络断流 */
      reset_mocks(bb, bn);
      g_chunk_max = 1024;
      g_fail_at = (int)(bn / 2);
      remove(outp);
      {
        char lzout[1200];
        snprintf(lzout, sizeof(lzout), "%s/test_lzss20m_rar4.pkg", work);
        remove(lzout);
        memset(&req, 0, sizeof(req));
        req.url = "http://mock/rar"; req.out_dir = work; req.task_id = 78;
        rc = rar_stream_run(&req, err, sizeof(err));
        CHECK(rc == RAR_RUN_NET && g_done_calls == 0 && g_abort_calls == 1 &&
              file_exists(lzout) == 0 && file_exists(tmpp) == 0,
              "断网中途失败 rc=%d abort=%d done=%d err=%s", rc, g_abort_calls, g_done_calls, err);
      }

      /* 暂停 */
      {
        volatile int pause_v = 0, cancel_v = 0;
        char lzout[1200];
        snprintf(lzout, sizeof(lzout), "%s/test_lzss20m_rar4.pkg", work);
        reset_mocks(bb, bn);
        g_chunk_max = 1024;
        g_pause_at = (int)(bn / 2);
        g_cur_pause = &pause_v;
        g_cur_cancel = &cancel_v;
        req.cancel = &cancel_v; req.pause = &pause_v;
        rc = rar_stream_run(&req, err, sizeof(err));
        CHECK(rc == RAR_RUN_PAUSED && g_done_calls == 0 &&
              ((g_begin_calls == 1 && g_abort_calls == 1) || (g_begin_calls == 0 && g_abort_calls == 0)) &&
              file_exists(lzout) == 0 && file_exists(tmpp) == 0,
              "暂停返回 PAUSED（不被 cancel 抢先）rc=%d begin=%d abort=%d done=%d sent=%lld err=%s", rc, g_begin_calls, g_abort_calls, g_done_calls, g_mock_sent, err);
      }

      /* 取消 */
      {
        volatile int cancel_v = 0;
        char lzout[1200];
        snprintf(lzout, sizeof(lzout), "%s/test_lzss20m_rar4.pkg", work);
        reset_mocks(bb, bn);
        g_chunk_max = 1024;
        g_cancel_at = (int)(bn / 3);
        g_cur_cancel = &cancel_v;
        req.cancel = &cancel_v; req.pause = NULL;
        rc = rar_stream_run(&req, err, sizeof(err));
        CHECK(rc == RAR_RUN_CANCELED && g_done_calls == 0 &&
              file_exists(lzout) == 0 && file_exists(tmpp) == 0,
              "取消返回 CANCELED 并清理临时文件 rc=%d", rc);
      }
      free(bb);
    }

    /* 损坏数据（翻转存储 pkg 数据区中间一字节 → libarchive CRC 校验必须失败） */
    snprintf(path, sizeof(path), "%s/syn_stored_rar5.rar", dir);
    b = read_file(path, &n);
    if(b) {
      long long noff = 0;
      rar_pkg_info ci;
      int src = rar_scan_at(b, n, 0, (long long)n, &ci, &noff, reason, sizeof(reason), 0);
      CHECK(src == RAR_SCAN_FOUND, "找到损坏测试目标");
      b[(size_t)ci.data_off + (size_t)(ci.pkg_size / 2)] ^= 0xFF;
      reset_mocks(b, n);
      remove(out_path_for(work, ci.pkg_name));
      memset(&req, 0, sizeof(req));
      req.url = "http://mock/rar"; req.out_dir = work; req.task_id = 79;
      req.has_crc = ci.has_crc; req.expected_crc = ci.crc32;
      rc = rar_stream_run(&req, err, sizeof(err));
      CHECK(rc != RAR_RUN_OK && g_done_calls == 0 &&
            file_exists(out_path_for(work, ci.pkg_name)) == 0,
            "数据损坏时不报完成、不产出最终 pkg：rc=%d done=%d err=%s", rc, g_done_calls, err);
      free(b);
    }
  }

  {
    char zdir[1200];

    snprintf(zdir, sizeof(zdir), "%s/zip", dir);
    run_zip_tests(zdir, dir);
    run_multi_tests(dir, zdir, work);
    run_after_install_tests(dir, zdir, work);
  }
  run_wfm_helper_protocol_tests();
  rar_stream_set_test_hooks(NULL, NULL);
  printf("\n结果：通过 %d 项，失败 %d 项\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}

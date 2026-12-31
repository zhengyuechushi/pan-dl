/* 单个压缩包（.rar / .zip）内 .pkg/.fpkg 的边下边装：头部扫描 + 顺序流式解压供数。
 *
 * 许可说明：本项目整体 GPLv3；RAR 顺序解压使用内嵌 BSD-2-Clause libarchive
 * （third_party/libarchive），ZIP Deflate 解压使用内嵌 MIT miniz tinfl
 * （third_party/miniz），许可均与 GPL 兼容。本文件自身也是 GPL-3.0-or-later。 */

#include "rarstream.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "archive.h"
#include "archive_entry.h"
#include "boot.h"
#include "inst.h"

#ifndef MINIZ_NO_STDIO
#define MINIZ_NO_STDIO
#endif
#ifndef MINIZ_NO_TIME
#define MINIZ_NO_TIME
#endif
#ifndef MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_ARCHIVE_APIS
#endif
#ifndef MINIZ_NO_ZLIB_APIS
#define MINIZ_NO_ZLIB_APIS
#endif
#include "miniz.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

/* 0.24.0 内置解压进度回调（dl.c 注册，见 rarstream.h）。 */
static void (*g_extract_progress_cb)(int task_id, long long done,
                                     long long total);

void
rar_set_extract_progress(void (*cb)(int task_id, long long done,
                                    long long total)) {
  g_extract_progress_cb = cb;
}


#ifdef _WIN32
/* 仅供 Windows 主机单元测试链接运行：PS5 musl 走原生 POSIX pwrite/fsync/fchmod。 */
#include <direct.h>
#include <io.h>
#define rs_mkdir(p) _mkdir(p)
static pthread_mutex_t g_win_io_lock = PTHREAD_MUTEX_INITIALIZER;
static ssize_t
win_compat_pwrite(int fd, const void *buf, size_t n, off_t off) {
  ssize_t r;

  pthread_mutex_lock(&g_win_io_lock);
  r = (_lseeki64(fd, (__int64)off, SEEK_SET) < 0)
          ? -1 : (ssize_t)_write(fd, buf, (unsigned int)n);
  pthread_mutex_unlock(&g_win_io_lock);
  return r;
}
#define pwrite(fd, b, n, o) win_compat_pwrite((fd), (b), (n), (o))
#define fsync(fd) _commit(fd)
#define fchmod(fd, mode) (0)
#else
#define rs_mkdir(p) mkdir((p), 0777)
#endif

/* ------------------------------------------------------------- 基础工具 -- */

static uint16_t
le16(const unsigned char *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
le32(const unsigned char *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static uint64_t
le64(const unsigned char *p) {
  return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

/* IEEE CRC-32（与 zlib crc32 / libarchive archive_crc32 一致：
 * 初值 0xFFFFFFFF，末尾取反）。表驱动，大包流式校验不拖慢解压速度。
 * RAR4 头取低 16 位，RAR5 头取全 32 位。 */
static void
crc32_table(uint32_t t[256]) {
  uint32_t v;
  unsigned i;
  int k;

  for(i = 0; i < 256; i++) {
    v = i;
    for(k = 0; k < 8; k++) {
      v = (v >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(v & 1u)));
    }
    t[i] = v;
  }
}

static uint32_t
crc32_upd(uint32_t tab[256], uint32_t c, const unsigned char *p, size_t n) {
  size_t i;

  c ^= 0xFFFFFFFFu;
  for(i = 0; i < n; i++) {
    c = tab[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
  }
  return c ^ 0xFFFFFFFFu;
}

static uint32_t
crc32_ieee(const unsigned char *p, size_t n) {
  uint32_t tab[256];

  crc32_table(tab);
  return crc32_upd(tab, 0, p, n);
}

static int
lower_c(unsigned char c) {
  return (c >= 'A' && c <= 'Z') ? (int)(c + ('a' - 'A')) : (int)c;
}

static int
ends_with_ci(const char *s, size_t n, const char *ext, size_t elen) {
  size_t i;

  if(n < elen) {
    return 0;
  }
  for(i = 0; i < elen; i++) {
    if(lower_c((unsigned char)s[n - elen + i]) != (int)(unsigned char)ext[i]) {
      return 0;
    }
  }
  return 1;
}

static int
is_pkg_bytes(const char *s, size_t n) {
  return ends_with_ci(s, n, ".pkg", 4) || ends_with_ci(s, n, ".fpkg", 5);
}

int
rar_name_is_rar(const char *name) {
  size_t n;

  if(!name) {
    return 0;
  }
  n = strlen(name);
  return ends_with_ci(name, n, ".rar", 4);
}

int
zip_name_is_zip(const char *name) {
  size_t n;

  if(!name) {
    return 0;
  }
  n = strlen(name);
  return ends_with_ci(name, n, ".zip", 4);
}

/* 取最后一个 '\' 或 '/' 之后的文件名（RAR4 常用 '\' 分隔，RAR5/zip 式用 '/'），
 * 并把控制字符与引号/反斜杠清洗掉，保证能安全用于本地路径与 JSON 展示。 */
static void
clean_basename(const char *src, size_t n, char *out, size_t cap) {
  size_t start = 0;
  size_t i;
  size_t w = 0;

  if(cap == 0) {
    return;
  }
  for(i = 0; i < n; i++) {
    if(src[i] == '\\' || src[i] == '/') {
      start = i + 1;
    }
  }
  for(i = start; i < n && w + 1 < cap; i++) {
    unsigned char c = (unsigned char)src[i];

    if(c < 0x20 || c == '"' || c == '\\' || c == '/' || c == '|') {
      c = '_';
    }
    out[w++] = (char)c;
  }
  out[w] = 0;
  /* 兜底：清洗后仍要是合法 .pkg/.fpkg，否则原样截断保留 */
  if(w == 0) {
    snprintf(out, cap, "package.pkg");
  }
}

/* 把压缩包内原始条目名清洗成安全的相对路径（'/' 分隔、不保留前导/尾随 '/'）：
 * 反斜杠统一成 '/'，跳过 "." 与空段，拒绝 ".."、绝对路径、控制字符、':' 与
 * 超长路径。成功返回 0，*is_dir（可为 NULL）填尾随 '/' 标记；失败返回 -1。 */
static int
sanitize_rel_path(const unsigned char *raw, size_t len, char *out, size_t cap,
                  int *is_dir) {
  char tmp[768];
  size_t i;
  size_t o = 0;
  size_t w = 0;
  size_t comp_start = 0;
  int dir = 0;

  if(is_dir) {
    *is_dir = 0;
  }
  if(!raw || len == 0 || len >= sizeof(tmp) || !out || cap < 2) {
    return -1;
  }
  for(i = 0; i < len; i++) {
    unsigned char c = raw[i];

    tmp[o++] = (c == '\\') ? '/' : (char)c;
  }
  /* Windows 风格盘符前缀或绝对路径直接拒绝 */
  if(tmp[0] == '/' || (o >= 2 && tmp[1] == ':')) {
    return -1;
  }
  while(o > 0 && tmp[o - 1] == '/') {
    dir = 1;
    o--;
  }
  if(o == 0) {
    return -1;
  }
  out[0] = 0;
  for(i = 0; i <= o; i++) {
    size_t clen;

    if(i < o && tmp[i] != '/') {
      continue;
    }
    clen = i - comp_start;
    if(clen > 0) {
      size_t k;

      if(clen == 1 && tmp[comp_start] == '.') {
        /* 当前目录段忽略 */
      } else if(clen == 2 && tmp[comp_start] == '.' &&
                tmp[comp_start + 1] == '.') {
        return -1;
      } else {
        for(k = 0; k < clen; k++) {
          unsigned char c = (unsigned char)tmp[comp_start + k];

          if(c < 0x20 || c == 0x7f || c == ':' || c == '\\') {
            return -1;
          }
        }
        if(w > 0) {
          if(w + 1 >= cap) {
            return -1;
          }
          out[w++] = '/';
        }
        if(w + clen >= cap) {
          return -1;
        }
        memcpy(out + w, tmp + comp_start, clen);
        w += clen;
      }
    }
    comp_start = i + 1;
  }
  out[w] = 0;
  if(w == 0) {
    return -1;
  }
  if(is_dir) {
    *is_dir = dir;
  }
  return 0;
}

/* out_dir + "/" + rel；成功 0，溢出 -1。 */
static int
join_out_path(const char *out_dir, const char *rel, char *full, size_t cap) {
  int n = snprintf(full, cap, "%s/%s", out_dir ? out_dir : "", rel ? rel : "");

  return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

/* 在 out_dir 下逐级创建 rel 的父目录（不含最后一段文件名）。成功 0，失败 -1。 */
static int
ensure_parent_dirs(const char *out_dir, const char *rel) {
  char full[1200];
  size_t n = strlen(rel ? rel : "");
  size_t i;

  for(i = 0; i < n; i++) {
    if(rel[i] == '/') {
      if(join_out_path(out_dir, rel, full, sizeof(full)) != 0) {
        return -1;
      }
      full[strlen(out_dir) + 1 + i] = 0;
      if(rs_mkdir(full) != 0 && errno != EEXIST) {
        return -1;
      }
    }
  }
  return 0;
}

/* 在 out_dir 下创建 rel 本身目录（含各级父目录）。 */
static int
ensure_dir_path(const char *out_dir, const char *rel) {
  char full[1200];

  if(ensure_parent_dirs(out_dir, rel) != 0) {
    return -1;
  }
  if(join_out_path(out_dir, rel, full, sizeof(full)) != 0) {
    return -1;
  }
  if(rs_mkdir(full) != 0 && errno != EEXIST) {
    return -1;
  }
  return 0;
}

/* 目标文件的临时同目录路径：<final 的父目录>/.pandl-rarpkg-<task>.part。 */
static int
make_target_tmp_path(const char *final_path, int task_id, char *tmp, size_t cap) {
  const char *slash = strrchr(final_path, '/');
  int n;

  if(!slash || slash == final_path) {
    n = snprintf(tmp, cap, ".pandl-rarpkg-%d.part", task_id);
  } else {
    n = snprintf(tmp, cap, "%.*s/.pandl-rarpkg-%d.part",
                 (int)(slash - final_path), final_path, task_id);
  }
  return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

static int
set_reason(int rc, char *reason, size_t cap, const char *msg) {
  if(reason && cap) {
    snprintf(reason, cap, "%s", msg ? msg : "");
  }
  return rc;
}

/* 从 b[*pos] 读取 RAR5 vint（7 位小端变长整数，最多 9 字节）。
 * 成功 1，越界/不完整 0。 */
static int
rvint(const unsigned char *b, size_t *pos, size_t end, uint64_t *out) {
  uint64_t v = 0;
  unsigned shift = 0;
  size_t p = *pos;
  int i;

  for(i = 0; i < 9; i++) {
    unsigned char c;

    if(p >= end) {
      return 0;
    }
    c = b[p++];
    if(i == 8 && (c & 0xFEu)) {
      return 0;
    }
    v |= (uint64_t)(c & 0x7Fu) << shift;
    if(!(c & 0x80u)) {
      *pos = p;
      *out = v;
      return 1;
    }
    shift += 7;
  }
  return 0;
}

static int
rar4_need(long long next_abs, long long file_size, long long *next_off,
          char *reason, size_t reason_cap) {
  if(next_abs < 0 || next_abs >= file_size) {
    return set_reason(RAR_SCAN_NO, reason, reason_cap,
                      "RAR 文件结构不完整或大小不符");
  }
  *next_off = next_abs;
  return RAR_SCAN_MORE;
}

/* ----------------------------------------------------------- RAR 头扫描 -- */

typedef struct {
  rar_pkg_info best;
  int found;
  int saw_end; /* 已到达 EndArc 或正常文件末尾（无候选时用于区分“无 pkg”与错误） */
  int any_encrypted; /* 0.17.9：见到任一加密文件条目/加密标志 */
  unsigned long long total_unp; /* 全包可解出文件解压后大小累计（0.17.5 空间预检） */
} rar_scan_acc;

/* 累计一个将被解出的条目的解压大小；溢出饱和到 LLONG_MAX。加密条目本地解压
 * 会跳过，不计入。 */
static void
rar_acc_unp(rar_scan_acc *acc, uint64_t unp, int skip) {
  if(!acc || skip || unp == 0) {
    return;
  }
  if(unp > (uint64_t)0x7fffffffffffffffULL ||
     acc->total_unp > (unsigned long long)0x7fffffffffffffffULL - unp) {
    acc->total_unp = (unsigned long long)0x7fffffffffffffffULL;
  } else {
    acc->total_unp += unp;
  }
}

static void
rar_offer_pkg(rar_scan_acc *acc, const rar_pkg_info *cand) {
  if(!acc->found || cand->pkg_size > acc->best.pkg_size) {
    acc->best = *cand;
  }
  acc->found = 1;
}

static int
rar_scan_finish(rar_scan_acc *acc, rar_pkg_info *info, char *reason,
                size_t reason_cap, const char *no_pkg_msg, int eof) {
  if(acc && acc->found) {
    if(info) {
      *info = acc->best;
      info->all_unp_size = (long long)acc->total_unp;
      info->any_encrypted = acc->any_encrypted;
    }
    if(reason && reason_cap) {
      reason[0] = 0;
    }
    return RAR_SCAN_FOUND;
  }
  if(acc && eof) {
    acc->saw_end = 1;
  }
  return set_reason(RAR_SCAN_NO, reason, reason_cap, no_pkg_msg);
}

static int
rar_scan_fail_or_best(rar_scan_acc *acc, rar_pkg_info *info, char *reason,
                      size_t reason_cap, const char *msg) {
  if(acc && acc->found) {
    return rar_scan_finish(acc, info, reason, reason_cap, msg, 0);
  }
  return set_reason(RAR_SCAN_NO, reason, reason_cap, msg);
}

static int
scan_rar4(const unsigned char *buf, size_t len, long long abs_off,
          long long file_size, rar_pkg_info *info, long long *next_off,
          char *reason, size_t reason_cap, rar_scan_acc *acc,
          int allow_split) {
  size_t off = 0;
  int guard = 0;

  if(abs_off == 0) {
    if(len < 7) {
      *next_off = 0;
      return RAR_SCAN_MORE;
    }
    if(memcmp(buf, "Rar!\x1a\x07\x00", 7) != 0) {
      return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                   "不是 RAR 压缩包");
    }
    off = 7;
  }

  for(;;) {
    unsigned htype;
    unsigned flags;
    size_t hsize;
    long long next_abs;

    if(acc && abs_off + (long long)off >= file_size) {
      return rar_scan_finish(acc, info, reason, reason_cap,
                             "压缩包内没有找到 .pkg/.fpkg", 1);
    }
    if(++guard > 4096) {
      return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                   "RAR 头部数量过多");
    }
    if(off > len || len - off < 7) {
      return rar4_need(abs_off + (long long)off, file_size, next_off, reason,
                       reason_cap);
    }
    htype = buf[off + 2];
    flags = (unsigned)le16(buf + off + 3);
    hsize = (size_t)le16(buf + off + 5);
    if(hsize < 7 || hsize > len - off) {
      if(hsize < 7) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR4 头长度异常");
      }
      return rar4_need(abs_off + (long long)off, file_size, next_off, reason,
                       reason_cap);
    }
    if((crc32_ieee(buf + off + 2, hsize - 2) & 0xFFFFu) != (uint32_t)le16(buf + off)) {
      return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                   "RAR4 头校验失败（可能是加密文件名或不支持的版本）");
    }

    if(htype == 0x73) { /* MAIN_HEAD */
      uint64_t pack = 0;
      if((flags & 0x0001u) && !allow_split) { /* MHD_VOLUME */
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "分卷压缩包不支持（请选单个非分卷 .rar）");
      }
      if(allow_split && (flags & 0x0080u)) { /* MHD_PASSWORD：加密块头/文件名 */
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "压缩包启用了文件名/头加密");
      }
      if((flags & 0x8000u) && hsize >= 11) {
        pack = le32(buf + off + 7);
      }
      next_abs = abs_off + (long long)off + (long long)hsize + (long long)pack;
      if(next_abs < 0 || next_abs > file_size) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR4 主头数据越界");
      }
      off = (size_t)(next_abs - abs_off);
      continue;
    }

    if(htype == 0x74) { /* LHD_FILE */
      unsigned char method_b;
      int large = (flags & 0x0100u) != 0;
      size_t name_off = 32 + (large ? 8 : 0);
      uint64_t pack = le32(buf + off + 7);
      uint64_t unp = le32(buf + off + 11);
      size_t name_size;
      long long data_abs;
      long long next_after;
      int is_dir = (flags & 0xE0u) == 0xE0u;
      int split_part = (flags & 0x0003u) != 0;

      if(hsize < name_off || hsize - name_off < 2) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR4 文件头过短");
      }
      if(large) {
        pack |= (uint64_t)le32(buf + off + 32) << 32;
        unp |= (uint64_t)le32(buf + off + 36) << 32;
      }
      name_size = (size_t)le16(buf + off + 26);
      if(name_size == 0 || name_size > hsize - name_off) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR4 文件名长度异常");
      }
      method_b = buf[off + 25];
      data_abs = abs_off + (long long)off + (long long)hsize;
      if(data_abs < 0 || data_abs > file_size || (uint64_t)pack > (uint64_t)file_size ||
         unp > (uint64_t)0x7fffffffffffffffULL) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR4 数据块越界");
      }
      if((long long)pack > file_size - data_abs) {
        if(!(allow_split && split_part)) {
          return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                       "RAR4 数据块越界");
        }
        /* 分卷：本卷数据在卷尾截断，跨卷部分在后续卷 */
        next_after = file_size;
      } else {
        next_after = data_abs + (long long)pack;
      }
      if(acc && (flags & 0x0004u)) {
        acc->any_encrypted = 1;
      }
      /* 0.24.0：跨卷条目只有最后一段的头记录整文件解压大小，中间/首段带
       * SPLIT_AFTER（0x0002）不累计，避免把所有分卷扫一遍时重复计入。 */
      rar_acc_unp(acc, unp,
                  is_dir || (flags & 0x0004u) || (flags & 0x0002u));

      if(!is_dir && is_pkg_bytes((const char *)buf + off + name_off, name_size)) {
        /* FHD_UNICODE（0x0200）时名称前段是 ANSI 名 + NUL + 编码后的 Unicode
         * 名，ANSI 段已够识别 .pkg 后缀和取文件名。 */
        size_t raw_n = name_size;
        size_t k;
        rar_pkg_info cand;

        for(k = 0; k < name_size; k++) {
          if(buf[off + name_off + k] == 0) {
            raw_n = k;
            break;
          }
        }
        if(raw_n == 0 ||
           !is_pkg_bytes((const char *)buf + off + name_off, raw_n)) {
          if(acc) {
            off = (size_t)(next_after - abs_off);
            continue;
          }
          return set_reason(RAR_SCAN_NO, reason, reason_cap, "文件名异常");
        }
        if(method_b < 0x30u || method_b > 0x35u) {
          return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                       "RAR4 压缩方法号异常");
        }
        memset(&cand, 0, sizeof(cand));
        cand.pkg_size = (long long)unp;
        cand.pack_size = (long long)pack;
        cand.data_off = data_abs;
        cand.method = (int)(method_b - 0x30u);
        cand.solid = (flags & 0x0010u) ? 1 : 0;
        cand.encrypted = (flags & 0x0004u) ? 1 : 0;
        cand.split = (flags & 0x0003u) ? 1 : 0;
        cand.format = 4;
        cand.crc32 = le32(buf + off + 16);
        cand.has_crc = cand.crc32 != 0 ? 1 : 0;
        clean_basename((const char *)buf + off + name_off, raw_n,
                       cand.pkg_name, sizeof(cand.pkg_name));
        if(!is_pkg_bytes(cand.pkg_name, strlen(cand.pkg_name)) ||
           sanitize_rel_path(buf + off + name_off, raw_n, cand.pkg_rel,
                             sizeof(cand.pkg_rel), NULL) != 0) {
          if(acc) {
            off = (size_t)(next_after - abs_off);
            continue;
          }
          return set_reason(RAR_SCAN_NO, reason, reason_cap, "pkg 文件名异常");
        }
        if(!acc) {
          if(cand.split && !allow_split) {
            return set_reason(RAR_SCAN_NO, reason, reason_cap,
                              "安装包被分卷切割，不是单个完整条目");
          }
          *info = cand;
          return RAR_SCAN_FOUND;
        }
        rar_offer_pkg(acc, &cand);
        if(cand.split && !allow_split) {
          return rar_scan_finish(acc, info, reason, reason_cap, "", 0);
        }
      }
      if(acc && next_after >= file_size) {
        return rar_scan_finish(acc, info, reason, reason_cap,
                               "压缩包内没有找到 .pkg/.fpkg", 1);
      }
      off = (size_t)(next_after - abs_off);
      continue;
    }

    if(htype == 0x7Bu) { /* ENDARC_HEAD */
      return rar_scan_finish(acc, info, reason, reason_cap,
                             "压缩包内没有找到 .pkg/.fpkg", 1);
    }

    /* 其它块（注释、AV 等）：有 0x8000 标志时跳过数据区 */
    {
      uint64_t pack = 0;

      if(flags & 0x8000u) {
        if(hsize < 11) {
          return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                       "RAR4 块长度异常");
        }
        pack = le32(buf + off + 7);
      }
      if(pack > (uint64_t)file_size) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR4 附加数据越界");
      }
      next_abs = abs_off + (long long)off + (long long)hsize + (long long)pack;
      if(next_abs < 0 || next_abs > file_size) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR4 块越界");
      }
      if(acc && next_abs >= file_size) {
        return rar_scan_finish(acc, info, reason, reason_cap,
                               "压缩包内没有找到 .pkg/.fpkg", 1);
      }
      off = (size_t)(next_abs - abs_off);
    }
  }
}

static int
scan_rar5(const unsigned char *buf, size_t len, long long abs_off,
          long long file_size, rar_pkg_info *info, long long *next_off,
          char *reason, size_t reason_cap, rar_scan_acc *acc,
          int allow_split) {
  size_t off = 0;
  int guard = 0;

  if(abs_off == 0) {
    if(len < 8) {
      *next_off = 0;
      return RAR_SCAN_MORE;
    }
    if(memcmp(buf, "Rar!\x1a\x07\x01\x00", 8) != 0) {
      return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                   "不是 RAR5 压缩包");
    }
    off = 8;
  }

  for(;;) {
    uint64_t raw_hsize = 0;
    size_t p;
    size_t hdr_size_len = 0;
    size_t hsize;
    size_t qend;
    size_t q;
    uint64_t hid = 0, hflags = 0, extra_size = 0, data_size = 0;
    long long cur_abs = abs_off + (long long)off;
    long long next_abs;
    int i;

    if(acc && cur_abs >= file_size) {
      return rar_scan_finish(acc, info, reason, reason_cap,
                             "压缩包内没有找到 .pkg/.fpkg", 1);
    }
    if(++guard > 4096) {
      return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                   "RAR5 头部数量过多");
    }
    if(off > len || len - off < 5) {
      return rar4_need(cur_abs, file_size, next_off, reason, reason_cap);
    }
    /* 先只读 raw_hdr_size 这个 vint（最多 9 字节） */
    for(i = 0; i < 9; i++) {
      unsigned char c;
      size_t at = off + 4 + (size_t)i;

      if(at >= len) {
        return rar4_need(cur_abs, file_size, next_off, reason, reason_cap);
      }
      c = buf[at];
      hdr_size_len++;
      if(i == 8 && (c & 0xFEu)) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR5 头长度编码异常");
      }
      raw_hsize |= (uint64_t)(c & 0x7Fu) << (7 * i);
      if(!(c & 0x80u)) {
        break;
      }
    }
    if(i == 9) {
      return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                   "RAR5 vint 过长");
    }
    if(raw_hsize < 3 || raw_hsize > 1024 * 1024) {
      return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                   "RAR5 头大小异常");
    }
    hsize = (size_t)raw_hsize + hdr_size_len; /* raw + 自身 vint 长度 = 数据头总长 */
    if(hsize > 1024 * 1024 || hsize > len - off - 4) {
      return rar4_need(cur_abs, file_size, next_off, reason, reason_cap);
    }
    if(crc32_ieee(buf + off + 4, hsize) != le32(buf + off)) {
      return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                   "RAR5 头 CRC32 不匹配");
    }

    p = off + 4 + hdr_size_len;
    qend = off + 4 + hsize;
    q = p;
    if(!rvint(buf, &q, qend, &hid) || !rvint(buf, &q, qend, &hflags)) {
      return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                   "RAR5 公共头字段缺失");
    }
    if(hflags & 0x1u) { /* HFL_EXTRA_DATA */
      if(!rvint(buf, &q, qend, &extra_size)) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR5 extra 字段缺失");
      }
      if(extra_size > (uint64_t)hsize) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR5 extra 大小异常");
      }
    }
    if(hflags & 0x2u) { /* HFL_DATA */
      if(!rvint(buf, &q, qend, &data_size)) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR5 data_size 缺失");
      }
    }

    if(hid == 1) { /* Main */
      uint64_t aflags = 0;

      if(!rvint(buf, &q, qend, &aflags)) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR5 主头字段缺失");
      }
      if((aflags & 0x1u) && !allow_split) { /* VOLUME */
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "分卷压缩包不支持（请选单个非分卷 .rar）");
      }
    } else if(hid == 4) { /* Crypt 头 */
      return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                   "压缩包启用了文件名/头加密，不支持");
    } else if(hid == 2) { /* File */
      uint64_t fflags = 0, unp = 0, attr = 0, ci = 0, host = 0, nlen = 0;
      size_t name_start;
      size_t extra_start;
      size_t extra_end;
      int encrypted = 0;
      int had_crc = 0;
      int split_part = (hflags & 0x18u) ? 1 : 0;
      uint32_t hdr_crc = 0;
      long long data_abs = cur_abs + (long long)(4 + hsize);

      if(!rvint(buf, &q, qend, &fflags) ||
         !rvint(buf, &q, qend, &unp) ||
         !rvint(buf, &q, qend, &attr)) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR5 文件字段缺失");
      }
      if(fflags & 0x2u) { /* UTIME */
        if(qend - q < 4) {
          return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                       "RAR5 mtime 越界");
        }
        q += 4;
      }
      if(fflags & 0x4u) { /* CRC32 */
        if(qend - q < 4) {
          return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                       "RAR5 crc 越界");
        }
        hdr_crc = le32(buf + q);
        had_crc = hdr_crc != 0 ? 1 : 0;
        q += 4;
      }
      if(!rvint(buf, &q, qend, &ci) ||
         !rvint(buf, &q, qend, &host) ||
         !rvint(buf, &q, qend, &nlen)) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR5 压缩/名称字段缺失");
      }
      if(host > 1 || nlen == 0 || nlen > (uint64_t)(qend - q)) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR5 文件名长度异常");
      }
      name_start = q;
      q += (size_t)nlen;
      extra_start = q;
      extra_end = extra_start + (size_t)extra_size;
      if(extra_end > qend) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR5 extra 越界");
      }
      /* extra 数据区紧跟在文件名之后（已与 libarchive rar5.c 核对）：
       * 每条记录 vint rec_sz（含自身 vint 长度），随后 vint field_id。 */
      if(extra_end > extra_start) {
        size_t rp = extra_start;

        while(rp < extra_end) {
          size_t rstart = rp;
          uint64_t rec_sz = 0, fid = 0;
          size_t rend;

          if(!rvint(buf, &rp, extra_end, &rec_sz) || rec_sz == 0 ||
             rec_sz > (uint64_t)(extra_end - rstart)) {
            break;
          }
          rend = rstart + (size_t)rec_sz;
          if(!rvint(buf, &rp, rend, &fid)) {
            break;
          }
          if(fid == 0x01u) { /* EX_CRYPT */
            encrypted = 1;
          }
          rp = rend;
        }
      }

      if(data_abs < 0 || data_abs > file_size ||
         data_size > (uint64_t)file_size) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR5 数据区越界");
      }
      if((int64_t)data_size > file_size - data_abs) {
        if(!(allow_split && split_part)) {
          return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                       "RAR5 数据区越界");
        }
        next_abs = file_size;
      } else {
        next_abs = data_abs + (long long)data_size;
      }
      if(acc && encrypted) {
        acc->any_encrypted = 1;
      }
      /* 0.24.0：HFL_SPLITAFTER（0x0010）的段不累计（整文件大小记在末段头）。 */
      rar_acc_unp(acc, unp,
                  (fflags & 0x1u) || encrypted || (hflags & 0x10u));
      if(!(fflags & 0x1u) &&
         is_pkg_bytes((const char *)buf + name_start, (size_t)nlen)) {
        rar_pkg_info cand;

        memset(&cand, 0, sizeof(cand));
        cand.pkg_size = unp <= (uint64_t)0x7fffffffffffffffULL ? (long long)unp : 0;
        cand.pack_size = (long long)data_size;
        cand.data_off = data_abs;
        cand.method = (int)((ci >> 7) & 7u);
        cand.solid = (ci & 0x40u) ? 1 : 0;
        cand.encrypted = encrypted;
        cand.split = (hflags & 0x18u) ? 1 : 0;
        /* libarchive RAR5 按 (ci>>10)&15 算字典窗口，已放宽到 shift 14
         * （2048 MiB）；shift 15（4096 MiB）在解压器里必然报错，预检直接
         * 标不支持，避免先下载整个压缩包再失败。 */
        cand.dict_shift = (int)((ci >> 10) & 15u);
        cand.unsupported = ((fflags & 0x8u) ||
                            cand.dict_shift > RAR5_MAX_DICT_SHIFT ||
                            unp > (uint64_t)0x7fffffffffffffffULL) ? 1 : 0;
        cand.format = 5;
        cand.crc32 = hdr_crc;
        cand.has_crc = had_crc;
        clean_basename((const char *)buf + name_start, (size_t)nlen,
                       cand.pkg_name, sizeof(cand.pkg_name));
        if(!is_pkg_bytes(cand.pkg_name, strlen(cand.pkg_name)) ||
           sanitize_rel_path(buf + name_start, (size_t)nlen, cand.pkg_rel,
                             sizeof(cand.pkg_rel), NULL) != 0) {
          if(acc) {
            if(next_abs >= file_size) {
              return rar_scan_finish(acc, info, reason, reason_cap,
                                     "压缩包内没有找到 .pkg/.fpkg", 1);
            }
            off = (size_t)(next_abs - abs_off);
            continue;
          }
          return set_reason(RAR_SCAN_NO, reason, reason_cap, "pkg 文件名异常");
        }
        if(!acc) {
          if(cand.split && !allow_split) {
            return set_reason(RAR_SCAN_NO, reason, reason_cap,
                              "安装包跨卷分片，不是单个完整条目");
          }
          if(cand.unsupported) {
            return set_reason(RAR_SCAN_NO, reason, reason_cap,
                              (cand.dict_shift > RAR5_MAX_DICT_SHIFT) ?
                                "RAR5 字典超过解压上限 2048 MiB，不支持" :
                              (fflags & 0x8u) ?
                                "安装包未声明解压后大小，不支持" : "安装包过大");
          }
          *info = cand;
          return RAR_SCAN_FOUND;
        }
        rar_offer_pkg(acc, &cand);
        if(cand.split && !allow_split) {
          return rar_scan_finish(acc, info, reason, reason_cap, "", 0);
        }
      }
      /* 非目标条目或已记录候选：跳到下一个块头 */
      if(next_abs < cur_abs) {
        return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                     "RAR5 偏移回退异常");
      }
      if(next_abs >= file_size) {
        return rar_scan_finish(acc, info, reason, reason_cap,
                               "压缩包内没有找到 .pkg/.fpkg", 1);
      }
      off = (size_t)(next_abs - abs_off);
      continue;
    } else if(hid == 5) { /* EndArc */
      return rar_scan_finish(acc, info, reason, reason_cap,
                             "压缩包内没有找到 .pkg/.fpkg", 1);
    }

    /* Main / Service / 未知块：按 HFL_DATA 跳过数据 */
    if(data_size > (uint64_t)file_size) {
      return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                   "RAR5 数据大小异常");
    }
    next_abs = cur_abs + (long long)(4 + hsize) + (long long)data_size;
    if(next_abs > file_size) {
      return rar_scan_fail_or_best(acc, info, reason, reason_cap,
                                   "RAR5 块越界");
    }
    if(next_abs >= file_size) {
      return rar_scan_finish(acc, info, reason, reason_cap,
                             "压缩包内没有找到 .pkg/.fpkg", 1);
    }
    off = (size_t)(next_abs - abs_off);
  }
}
int
rar_scan_at(const unsigned char *buf, size_t len, long long abs_off,
            long long file_size, rar_pkg_info *info, long long *next_off,
            char *reason, size_t reason_cap, int fmt_hint) {
  if(reason && reason_cap) {
    reason[0] = 0;
  }
  if(next_off) {
    *next_off = abs_off > 0 ? abs_off : 0;
  }
  if(!buf || !info || !next_off || abs_off < 0 || file_size <= abs_off) {
    return set_reason(RAR_SCAN_NO, reason, reason_cap, "扫描参数无效");
  }
  memset(info, 0, sizeof(*info));

  /* 非零 abs_off 时只有确定格式后才能识别；7/8 字节前缀已足以区分 RAR4/RAR5：
   * 若窗口首字节不像任何 RAR4 块头（例如跳到了块中间），会由 CRC 检查拒绝。 */
  if(abs_off == 0) {
    if(len < 8) {
      *next_off = 0;
      return RAR_SCAN_MORE;
    }
    if(memcmp(buf, "Rar!\x1a\x07\x01\x00", 8) == 0) {
      return scan_rar5(buf, len, abs_off, file_size, info, next_off, reason,
                       reason_cap, NULL, 0);
    }
    if(memcmp(buf, "Rar!\x1a\x07\x00", 7) == 0) {
      return scan_rar4(buf, len, abs_off, file_size, info, next_off, reason,
                       reason_cap, NULL, 0);
    }
    return set_reason(RAR_SCAN_NO, reason, reason_cap, "不是 RAR 压缩包");
  }

  if(fmt_hint == 4) {
    return scan_rar4(buf, len, abs_off, file_size, info, next_off, reason,
                     reason_cap, NULL, 0);
  }
  if(fmt_hint == 5) {
    return scan_rar5(buf, len, abs_off, file_size, info, next_off, reason,
                     reason_cap, NULL, 0);
  }

  /* 非零起点未给 fmt_hint 时的兜底启发式：先试 RAR4（CRC 把关），失败再试 RAR5。 */
  if(len >= 7) {
    unsigned char t = buf[2];
    uint16_t hs = le16(buf + 5);

    if((t == 0x73 || t == 0x74 || t == 0x7b || t == 0x7a) && hs >= 7 &&
       (size_t)hs <= 65536) {
      int rc = scan_rar4(buf, len, abs_off, file_size, info, next_off, NULL, 0,
                         NULL, 0);

      if(rc != RAR_SCAN_NO) {
        return rc;
      }
    }
  }
  return scan_rar5(buf, len, abs_off, file_size, info, next_off, reason,
                   reason_cap, NULL, 0);
}

/* 全包 RAR 扫描（通过区间读取回调按 4 MiB 窗口推进），在所有文件头中挑出
 * 解压后字节数最大的 .pkg/.fpkg。返回 RAR_PICK_OK / RAR_PICK_NOPKG / RAR_PICK_ERR；
 * 结构损坏或加密头等无法遍历且尚未找到 pkg 时返回 ERR；已找到候选后遇到尾部
 * 结构异常则保留已选候选返回 OK。
 * need_pkg=0（0.24.0 分卷整卷扫描）：本卷没有 pkg 也算扫描成功，返回 OK 并
 * 填 all_unp_size/any_encrypted；只有结构损坏/加密头/读取失败才返回 ERR。 */
static int
rar_pick_pkg_mode(rar_range_read_fn rd, void *ctx, long long file_size,
                  rar_pkg_info *best, char *reason, size_t reason_cap,
                  int allow_split, int need_pkg) {
  const long long WINSZ = 4LL * 1024 * 1024;
  unsigned char *buf = NULL;
  long long win_off = 0;
  int fmt = 0;
  int jumps;
  int rc;
  rar_scan_acc acc;
  char rsn[180];

  if(reason && reason_cap) {
    reason[0] = 0;
  }
  if(!rd || !best || file_size < 8) {
    set_reason(RAR_SCAN_NO, reason, reason_cap, "文件太小，不是 RAR 压缩包");
    return RAR_PICK_ERR;
  }
  if(!need_pkg) {
    memset(best, 0, sizeof(*best));
  }
  buf = (unsigned char *)malloc((size_t)WINSZ);
  if(!buf) {
    set_reason(RAR_SCAN_NO, reason, reason_cap, "内存不足（RAR 头扫描）");
    return RAR_PICK_ERR;
  }
  memset(&acc, 0, sizeof(acc));
  for(jumps = 0; jumps < 4096; jumps++) {
    long long win_end = win_off + WINSZ - 1;
    long long next_off = win_off;
    size_t got;
    size_t want;

    if(win_end >= file_size || win_end < win_off) {
      win_end = file_size - 1;
    }
    if(win_end < win_off) {
      rc = RAR_SCAN_NO;
      snprintf(rsn, sizeof(rsn), "RAR 扫描窗口越界");
      break;
    }
    want = (size_t)(win_end - win_off + 1);
    if(rd(ctx, win_off, want, buf) != 0) {
      free(buf);
      set_reason(RAR_SCAN_NO, reason, reason_cap, "读取 RAR 头失败");
      return RAR_PICK_ERR;
    }
    got = want;
    if(fmt == 0 && win_off == 0) {
      if(got >= 8 && memcmp(buf, "Rar!\x1a\x07\x01\x00", 8) == 0) {
        fmt = 5;
      } else if(got >= 7 && memcmp(buf, "Rar!\x1a\x07\x00", 7) == 0) {
        fmt = 4;
      } else {
        free(buf);
        set_reason(RAR_SCAN_NO, reason, reason_cap, "不是 RAR 压缩包");
        return RAR_PICK_ERR;
      }
    }
    rsn[0] = 0;
    if(fmt == 4) {
      rc = scan_rar4(buf, got, win_off, file_size, best, &next_off, rsn,
                     sizeof(rsn), &acc, allow_split);
    } else {
      rc = scan_rar5(buf, got, win_off, file_size, best, &next_off, rsn,
                     sizeof(rsn), &acc, allow_split);
    }
    if(rc == RAR_SCAN_FOUND) {
      free(buf);
      return RAR_PICK_OK;
    }
    if(rc == RAR_SCAN_NO) {
      free(buf);
      if(acc.saw_end && !acc.found) {
        if(!need_pkg) {
          *best = acc.best;
          best->all_unp_size = (long long)acc.total_unp;
          best->any_encrypted = acc.any_encrypted;
          return RAR_PICK_OK;
        }
        set_reason(RAR_SCAN_NO, reason, reason_cap,
                   rsn[0] ? rsn : "压缩包内没有找到 .pkg/.fpkg");
        return RAR_PICK_NOPKG;
      }
      if(acc.found) {
        *best = acc.best;
        best->all_unp_size = (long long)acc.total_unp;
        best->any_encrypted = acc.any_encrypted;
        return RAR_PICK_OK;
      }
      set_reason(RAR_SCAN_NO, reason, reason_cap,
                 rsn[0] ? rsn : "RAR 头扫描失败");
      return RAR_PICK_ERR;
    }
    /* RAR_SCAN_MORE：窗口边界必须严格推进 */
    if(next_off <= win_off || next_off >= file_size) {
      if(acc.found) {
        *best = acc.best;
        best->all_unp_size = (long long)acc.total_unp;
        best->any_encrypted = acc.any_encrypted;
        free(buf);
        return RAR_PICK_OK;
      }
      if(next_off >= file_size && acc.saw_end) {
        free(buf);
        if(!need_pkg) {
          *best = acc.best;
          best->all_unp_size = (long long)acc.total_unp;
          best->any_encrypted = acc.any_encrypted;
          return RAR_PICK_OK;
        }
        set_reason(RAR_SCAN_NO, reason, reason_cap,
                   "压缩包内没有找到 .pkg/.fpkg");
        return RAR_PICK_NOPKG;
      }
      free(buf);
      set_reason(RAR_SCAN_NO, reason, reason_cap,
                 "RAR 头扫描无法继续（结构异常或不支持）");
      return RAR_PICK_ERR;
    }
    win_off = next_off;
  }
  free(buf);
  if(acc.found) {
    *best = acc.best;
    best->all_unp_size = (long long)acc.total_unp;
    best->any_encrypted = acc.any_encrypted;
    return RAR_PICK_OK;
  }
  set_reason(RAR_SCAN_NO, reason, reason_cap,
             rsn[0] ? rsn : "RAR 头数量过多或扫描未完成");
  return RAR_PICK_ERR;
}

int
rar_pick_pkg(rar_range_read_fn rd, void *ctx, long long file_size,
             rar_pkg_info *best, char *reason, size_t reason_cap) {
  return rar_pick_pkg_mode(rd, ctx, file_size, best, reason, reason_cap, 0, 1);
}

int
rar_split_pick_pkg(rar_range_read_fn rd, void *ctx, long long file_size,
                   rar_pkg_info *best, char *reason, size_t reason_cap) {
  return rar_pick_pkg_mode(rd, ctx, file_size, best, reason, reason_cap, 1, 1);
}

int
rar_split_scan_volume(rar_range_read_fn rd, void *ctx, long long file_size,
                      rar_pkg_info *best, char *reason, size_t reason_cap) {
  return rar_pick_pkg_mode(rd, ctx, file_size, best, reason, reason_cap, 1, 0);
}

/* ------------------------------------------------------- ZIP 头部扫描 -- */

#define ZIP_EOCD_SIG 0x06054b50u
#define ZIP_Z64_LOC_SIG 0x07064b50u
#define ZIP_Z64_END_SIG 0x06064b50u
#define ZIP_CDIR_SIG 0x02014b50u
#define ZIP_LFH_SIG 0x04034b50u
#define ZIP_CD_CHUNK (64u * 1024u)

/* 中央目录顺序缓冲读取器：整个中央目录限制在 [cd_off, cd_off + cd_size) 内，
 * 通过调用方的 zip_range_read_fn 分块拉取，不需要一次性把中央目录读进内存。 */
typedef struct {
  zip_range_read_fn rd;
  void *ctx;
  long long pos;      /* 源中下一个尚未读入缓冲的字节绝对偏移 */
  long long end;      /* 可读上限（不含） */
  unsigned char *buf;
  size_t start;       /* buf 内已消费起点 */
  size_t avail;       /* buf 内未消费字节数 */
} zc_reader;

static int
zc_read(zc_reader *z, unsigned char *dst, size_t n) {
  while(n > 0) {
    size_t take;

    if(z->avail == 0) {
      long long left;
      size_t want;
      int rc;

      if(z->pos >= z->end) {
        return -1;
      }
      left = z->end - z->pos;
      want = (left > (long long)ZIP_CD_CHUNK) ? ZIP_CD_CHUNK : (size_t)left;
      rc = z->rd(z->ctx, z->pos, want, z->buf);
      if(rc != 0 || want == 0) {
        return -1;
      }
      z->start = 0;
      z->avail = want;
      z->pos += (long long)want;
    }
    take = z->avail < n ? z->avail : n;
    if(dst) {
      memcpy(dst, z->buf + z->start, take);
    }
    z->start += take;
    z->avail -= take;
    n -= take;
    dst = dst ? dst + take : NULL;
  }
  return 0;
}

int
zip_scan_pkg(zip_range_read_fn rd, void *ctx, long long file_size,
             rar_pkg_info *info, char *reason, size_t reason_cap) {
  const size_t TAIL_CAP = 22u + 65535u;
  unsigned char *tbuf = NULL;
  unsigned char *ebuf = NULL;
  long long tail_off;
  size_t tlen;
  long long epos = -1;
  long long epass2 = -1;
  uint64_t tot64 = 0;
  uint64_t cs64 = 0;
  uint64_t co64 = 0;
  unsigned char zbuf[56];
  unsigned char *cd_buf = NULL;
  zc_reader zr;
  int found = 0;
  uint64_t idx;
  int res = RAR_SCAN_NO;
  char msg[160];

  if(!rd || !info || file_size < 22) {
    return set_reason(RAR_SCAN_NO, reason, reason_cap, "文件太小，不是 ZIP 压缩包");
  }
  if(reason && reason_cap) {
    reason[0] = 0;
  }
  memset(info, 0, sizeof(*info));

  tlen = (file_size < (long long)TAIL_CAP) ? (size_t)file_size : TAIL_CAP;
  tail_off = file_size - (long long)tlen;
  tbuf = (unsigned char *)malloc(tlen);
  ebuf = (unsigned char *)malloc(131072u); /* fn(<=65535) + extra(<=65535) */
  cd_buf = (unsigned char *)malloc(ZIP_CD_CHUNK);
  if(!tbuf || !ebuf || !cd_buf) {
    free(tbuf);
    free(ebuf);
    free(cd_buf);
    return set_reason(RAR_SCAN_NO, reason, reason_cap, "内存不足（ZIP 头扫描）");
  }
  if(rd(ctx, tail_off, tlen, tbuf) != 0) {
    res = set_reason(RAR_SCAN_NO, reason, reason_cap, "读取 ZIP 尾部目录失败");
    goto out;
  }

  for(long long i = (long long)tlen - 22; i >= 0; i--) {
    uint32_t sig = le32(tbuf + i);
    size_t clen;

    if(sig != ZIP_EOCD_SIG) {
      continue;
    }
    clen = le16(tbuf + i + 20);
    if(i + 22 + (long long)clen == (long long)tlen) {
      epos = i;
      break;
    }
    if(epass2 < 0 && i + 22 + (long long)clen <= (long long)tlen) {
      epass2 = i;
    }
  }
  if(epos < 0) {
    epos = epass2;
  }
  if(epos < 0) {
    res = set_reason(RAR_SCAN_NO, reason, reason_cap, "没有找到 ZIP 中央目录结束记录");
    goto out;
  }

  {
    const unsigned char *e = tbuf + epos;
    uint32_t dsk = le16(e + 4);
    uint32_t csk = le16(e + 6);
    uint32_t edsk = le16(e + 8);
    uint32_t tot16 = le16(e + 10);
    uint32_t cs32 = le32(e + 12);
    uint32_t co32 = le32(e + 16);

    if(dsk != 0 || csk != 0 || edsk != tot16) {
      res = set_reason(RAR_SCAN_NO, reason, reason_cap, "分卷 ZIP 不支持");
      goto out;
    }
    if(tot16 == 0xffffu || cs32 == 0xffffffffu || co32 == 0xffffffffu) {
      /* ZIP64：EOCD 前 20 字节必为 locator（epos >= 22 故不会越出 tbuf） */
      const unsigned char *loc;
      uint64_t zoff;

      if(epos < 20 || le32(tbuf + epos - 20) != ZIP_Z64_LOC_SIG) {
        res = set_reason(RAR_SCAN_NO, reason, reason_cap, "缺少 ZIP64 目录定位记录");
        goto out;
      }
      loc = tbuf + epos - 20;
      if(le32(loc + 4) != 0 || le32(loc + 16) != 1) {
        res = set_reason(RAR_SCAN_NO, reason, reason_cap, "分卷 ZIP64 不支持");
        goto out;
      }
      zoff = le64(loc + 8);
      if(zoff > (uint64_t)(file_size > 56 ? file_size - 56 : 0)) {
        res = set_reason(RAR_SCAN_NO, reason, reason_cap, "ZIP64 记录偏移越界");
        goto out;
      }
      if(rd(ctx, (long long)zoff, 56, zbuf) != 0 || le32(zbuf) != ZIP_Z64_END_SIG) {
        res = set_reason(RAR_SCAN_NO, reason, reason_cap, "读取 ZIP64 结束记录失败");
        goto out;
      }
      if(le32(zbuf + 16) != 0 || le32(zbuf + 20) != 0 ||
         le64(zbuf + 24) != le64(zbuf + 32)) {
        res = set_reason(RAR_SCAN_NO, reason, reason_cap, "分卷 ZIP64 不支持");
        goto out;
      }
      tot64 = le64(zbuf + 32);
      cs64 = le64(zbuf + 40);
      co64 = le64(zbuf + 48);
    } else {
      tot64 = tot16;
      cs64 = cs32;
      co64 = co32;
    }
  }

  if(tot64 == 0 || tot64 > 1000000ULL || cs64 == 0 || cs64 > (64ULL << 20) ||
     co64 >= (uint64_t)file_size || cs64 > (uint64_t)(file_size - (long long)co64)) {
    res = set_reason(RAR_SCAN_NO, reason, reason_cap, "ZIP 中央目录范围异常");
    goto out;
  }

  zr.rd = rd;
  zr.ctx = ctx;
  zr.pos = (long long)co64;
  zr.end = (long long)co64 + (long long)cs64;
  zr.buf = cd_buf;
  zr.start = 0;
  zr.avail = 0;

  for(idx = 0; idx < tot64; idx++) {
    unsigned char hdr[46];
    uint16_t flags;
    uint16_t method;
    uint16_t fn_len;
    uint16_t ex_len;
    uint16_t cm_len;
    uint16_t disk32;
    uint32_t crc32;
    uint32_t usize32;
    uint32_t csize32;
    uint32_t lho32;
    uint64_t usize64;
    uint64_t csize64;
    uint64_t lho64;
    uint32_t dstart64 = 0;
    char clean[256];
    size_t ep = 0;
    const unsigned char *z64d = NULL;
    size_t z64sz = 0;
    int has_aes = 0;

    if(zc_read(&zr, hdr, 46) != 0 || le32(hdr) != ZIP_CDIR_SIG) {
      res = set_reason(RAR_SCAN_NO, reason, reason_cap, "ZIP 中央目录项损坏");
      goto out;
    }
    flags = le16(hdr + 8);
    method = le16(hdr + 10);
    crc32 = le32(hdr + 16);
    csize32 = le32(hdr + 20);
    usize32 = le32(hdr + 24);
    fn_len = le16(hdr + 28);
    ex_len = le16(hdr + 30);
    cm_len = le16(hdr + 32);
    disk32 = le16(hdr + 34);
    lho32 = le32(hdr + 42);
    if((size_t)fn_len + (size_t)ex_len > 131072u ||
       zc_read(&zr, ebuf, (size_t)fn_len + (size_t)ex_len) != 0 ||
       (cm_len > 0 && zc_read(&zr, NULL, cm_len) != 0)) {
      res = set_reason(RAR_SCAN_NO, reason, reason_cap, "ZIP 目录项字段不完整");
      goto out;
    }
    if(fn_len == 0 || ebuf[fn_len - 1] == '/' || ebuf[fn_len - 1] == '\\') {
      continue; /* 目录项 */
    }
    clean_basename((const char *)ebuf, fn_len, clean, sizeof(clean));
    if(!is_pkg_bytes(clean, strlen(clean))) {
      continue;
    }

    /* 命中第一个 .pkg/.fpkg 条目：逐项检查是否适合流式供数 */
    if(flags & 1u || method == 99 || (flags & 0x40u)) {
      res = set_reason(RAR_SCAN_NO, reason, reason_cap, "内嵌安装包已加密，不支持");
      goto out;
    }
    usize64 = usize32;
    csize64 = csize32;
    lho64 = lho32;
    while(ep + 4 <= (size_t)ex_len) {
      uint16_t eid = le16(ebuf + fn_len + ep);
      uint16_t esz = le16(ebuf + fn_len + ep + 2);

      if((size_t)esz > (size_t)ex_len - ep - 4) {
        break;
      }
      if(eid == 0x9901u) {
        has_aes = 1;
      } else if(eid == 0x0001u) {
        z64d = ebuf + fn_len + ep + 4;
        z64sz = esz;
      }
      ep += (size_t)esz + 4;
    }
    if(has_aes) {
      res = set_reason(RAR_SCAN_NO, reason, reason_cap, "内嵌安装包为 AES 加密，不支持");
      goto out;
    }
    if(usize32 == 0xffffffffu || csize32 == 0xffffffffu ||
       lho32 == 0xffffffffu || disk32 == 0xffffu) {
      size_t zp = 0;

      if(!z64d) {
        res = set_reason(RAR_SCAN_NO, reason, reason_cap, "ZIP64 扩展字段缺失");
        goto out;
      }
      if(usize32 == 0xffffffffu) {
        if(z64sz - zp < 8) {
          goto z64_short;
        }
        usize64 = le64(z64d + zp);
        zp += 8;
      }
      if(csize32 == 0xffffffffu) {
        if(z64sz - zp < 8) {
          goto z64_short;
        }
        csize64 = le64(z64d + zp);
        zp += 8;
      }
      if(lho32 == 0xffffffffu) {
        if(z64sz - zp < 8) {
          goto z64_short;
        }
        lho64 = le64(z64d + zp);
        zp += 8;
      }
      if(disk32 == 0xffffu) {
        if(z64sz - zp < 4) {
          goto z64_short;
        }
        dstart64 = le32(z64d + zp);
        zp += 4;
      }
      goto z64_done;
    z64_short:
      res = set_reason(RAR_SCAN_NO, reason, reason_cap, "ZIP64 扩展字段长度不足");
      goto out;
    z64_done:;
    }
    if(disk32 != 0 || dstart64 != 0) {
      res = set_reason(RAR_SCAN_NO, reason, reason_cap, "分卷 ZIP 内嵌条目，不支持");
      goto out;
    }
    if(method != 0 && method != 8) {
      snprintf(msg, sizeof(msg), "内嵌安装包压缩方式 m%u 不支持（仅存储/Deflate）",
               (unsigned)method);
      res = set_reason(RAR_SCAN_NO, reason, reason_cap, msg);
      goto out;
    }
    if(usize64 == 0 || csize64 == 0 || usize64 > 0x7fffffffffffffffULL ||
       csize64 > 0x7fffffffffffffffULL || lho64 >= (uint64_t)file_size ||
       lho64 > (uint64_t)(file_size - 30)) {
      res = set_reason(RAR_SCAN_NO, reason, reason_cap, "ZIP 内嵌条目大小或偏移异常");
      goto out;
    }
    if(method == 0 && csize64 != usize64) {
      res = set_reason(RAR_SCAN_NO, reason, reason_cap, "存储模式压缩大小不一致");
      goto out;
    }
    {
      /* 回读局部文件头拿真实数据起点（含局部 extra 偏移） */
      unsigned char lh[30];
      uint16_t lfn;
      uint16_t lex;
      uint64_t data_off;

      if(rd(ctx, (long long)lho64, 30, lh) != 0 || le32(lh) != ZIP_LFH_SIG) {
        res = set_reason(RAR_SCAN_NO, reason, reason_cap, "ZIP 局部文件头读取失败");
        goto out;
      }
      if((le16(lh + 6) & 1u) != 0 || le16(lh + 8) != method) {
        res = set_reason(RAR_SCAN_NO, reason, reason_cap,
                         "ZIP 局部头加密标志或方法不一致");
        goto out;
      }
      lfn = le16(lh + 26);
      lex = le16(lh + 28);
      data_off = lho64 + 30ULL + lfn + lex;
      if(data_off > (uint64_t)file_size ||
         csize64 > (uint64_t)file_size - data_off) {
        res = set_reason(RAR_SCAN_NO, reason, reason_cap, "ZIP 数据区超出文件末尾");
        goto out;
      }
      info->pkg_size = (long long)usize64;
      info->pack_size = (long long)csize64;
      info->data_off = (long long)data_off;
      info->method = method;
      info->solid = 0; /* ZIP 没有固实压缩 */
      info->encrypted = 0;
      info->format = 0;
      info->crc32 = crc32;
      info->has_crc = crc32 != 0 ? 1 : 0;
      snprintf(info->pkg_name, sizeof(info->pkg_name), "%s", clean);
      found = 1;
      break;
    }
  }

  if(!found) {
    res = set_reason(RAR_SCAN_NO, reason, reason_cap, "压缩包内没有找到 .pkg/.fpkg");
    goto out;
  }
  res = RAR_SCAN_FOUND;

out:
  free(tbuf);
  free(ebuf);
  free(cd_buf);
  return res;
}

/* 全包挑选最大 pkg 的 ZIP 扫描：与 zip_scan_pkg 共享同一套 EOCD/ZIP64/中央目录
 * 解析规则，但遍历全部条目、不因某个 pkg 加密/压缩方式不支持提前退出，而是把
 * 标志记进 best，供调用方区分“无 pkg”与“有 pkg 但解不了”；out_entries 非空
 * 时按 data_off 升序返回全部可解析条目（含目录）供全量解压。 */
static int
zip_entry_cmp(const void *a, const void *b) {
  const zip_arc_entry *x = (const zip_arc_entry *)a;
  const zip_arc_entry *y = (const zip_arc_entry *)b;

  if(x->is_dir != y->is_dir) {
    return x->is_dir ? -1 : 1;
  }
  if(x->data_off < y->data_off) {
    return -1;
  }
  if(x->data_off > y->data_off) {
    return 1;
  }
  return strcmp(x->rel, y->rel);
}

int
zip_pick_pkg(zip_range_read_fn rd, void *ctx, long long file_size,
             rar_pkg_info *best, zip_arc_entry **out_entries,
             int *out_count, char *reason, size_t reason_cap) {
  const size_t TAIL_CAP = 22u + 65535u;
  unsigned char *tbuf = NULL;
  unsigned char *ebuf = NULL;
  unsigned char *cd_buf = NULL;
  long long tail_off;
  size_t tlen;
  long long epos = -1;
  long long epass2 = -1;
  uint64_t tot64 = 0, cs64 = 0, co64 = 0;
  unsigned char zbuf[56];
  zc_reader zr;
  int found_any = 0;
  int have_best = 0;
  rar_pkg_info pick;
  uint64_t idx;
  int res = RAR_PICK_ERR;
  zip_arc_entry *list = NULL;
  int nlist = 0, clist = 0;
  int need_list = (out_entries && out_count) ? 1 : 0;

  if(reason && reason_cap) {
    reason[0] = 0;
  }
  if(out_entries) {
    *out_entries = NULL;
  }
  if(out_count) {
    *out_count = 0;
  }
  if(!rd || !best || file_size < 22) {
    set_reason(RAR_SCAN_NO, reason, reason_cap, "文件太小，不是 ZIP 压缩包");
    return RAR_PICK_ERR;
  }
  memset(&pick, 0, sizeof(pick));

#define ZIP_PICK_FAIL(msg)                                                    \
  do {                                                                        \
    set_reason(RAR_SCAN_NO, reason, reason_cap, (msg));                       \
    res = RAR_PICK_ERR;                                                       \
    goto out;                                                                 \
  } while(0)

  tlen = (file_size < (long long)TAIL_CAP) ? (size_t)file_size : TAIL_CAP;
  tail_off = file_size - (long long)tlen;
  tbuf = (unsigned char *)malloc(tlen);
  ebuf = (unsigned char *)malloc(131072u);
  cd_buf = (unsigned char *)malloc(ZIP_CD_CHUNK);
  if(!tbuf || !ebuf || !cd_buf) {
    ZIP_PICK_FAIL("内存不足（ZIP 头扫描）");
  }
  if(rd(ctx, tail_off, tlen, tbuf) != 0) {
    ZIP_PICK_FAIL("读取 ZIP 尾部目录失败");
  }

  for(long long i = (long long)tlen - 22; i >= 0; i--) {
    uint32_t sig = le32(tbuf + i);
    size_t clen;

    if(sig != ZIP_EOCD_SIG) {
      continue;
    }
    clen = le16(tbuf + i + 20);
    if(i + 22 + (long long)clen == (long long)tlen) {
      epos = i;
      break;
    }
    if(epass2 < 0 && i + 22 + (long long)clen <= (long long)tlen) {
      epass2 = i;
    }
  }
  if(epos < 0) {
    epos = epass2;
  }
  if(epos < 0) {
    ZIP_PICK_FAIL("没有找到 ZIP 中央目录结束记录");
  }

  {
    const unsigned char *e = tbuf + epos;
    uint32_t dsk = le16(e + 4);
    uint32_t csk = le16(e + 6);
    uint32_t edsk = le16(e + 8);
    uint32_t tot16 = le16(e + 10);
    uint32_t cs32 = le32(e + 12);
    uint32_t co32 = le32(e + 16);

    if(dsk != 0 || csk != 0 || edsk != tot16) {
      ZIP_PICK_FAIL("分卷 ZIP 不支持");
    }
    if(tot16 == 0xffffu || cs32 == 0xffffffffu || co32 == 0xffffffffu) {
      const unsigned char *loc;
      uint64_t zoff;

      if(epos < 20 || le32(tbuf + epos - 20) != ZIP_Z64_LOC_SIG) {
        ZIP_PICK_FAIL("缺少 ZIP64 目录定位记录");
      }
      loc = tbuf + epos - 20;
      if(le32(loc + 4) != 0 || le32(loc + 16) != 1) {
        ZIP_PICK_FAIL("分卷 ZIP64 不支持");
      }
      zoff = le64(loc + 8);
      if(zoff > (uint64_t)(file_size > 56 ? file_size - 56 : 0)) {
        ZIP_PICK_FAIL("ZIP64 记录偏移越界");
      }
      if(rd(ctx, (long long)zoff, 56, zbuf) != 0 ||
         le32(zbuf) != ZIP_Z64_END_SIG) {
        ZIP_PICK_FAIL("读取 ZIP64 结束记录失败");
      }
      if(le32(zbuf + 16) != 0 || le32(zbuf + 20) != 0 ||
         le64(zbuf + 24) != le64(zbuf + 32)) {
        ZIP_PICK_FAIL("分卷 ZIP64 不支持");
      }
      tot64 = le64(zbuf + 32);
      cs64 = le64(zbuf + 40);
      co64 = le64(zbuf + 48);
    } else {
      tot64 = tot16;
      cs64 = cs32;
      co64 = co32;
    }
  }

  if(tot64 == 0 || tot64 > 1000000ULL || cs64 == 0 || cs64 > (64ULL << 20) ||
     co64 >= (uint64_t)file_size ||
     cs64 > (uint64_t)(file_size - (long long)co64)) {
    ZIP_PICK_FAIL("ZIP 中央目录范围异常");
  }
  if(need_list && tot64 > ZIP_ARC_MAX_ENTRIES) {
    ZIP_PICK_FAIL("ZIP 包内条目数量过多（超过 4096），不支持");
  }

  zr.rd = rd;
  zr.ctx = ctx;
  zr.pos = (long long)co64;
  zr.end = (long long)co64 + (long long)cs64;
  zr.buf = cd_buf;
  zr.start = 0;
  zr.avail = 0;

  for(idx = 0; idx < tot64; idx++) {
    unsigned char hdr[46];
    uint16_t flags;
    uint16_t method;
    uint16_t fn_len;
    uint16_t ex_len;
    uint16_t cm_len;
    uint16_t disk32;
    uint32_t crc32;
    uint32_t usize32;
    uint32_t csize32;
    uint32_t lho32;
    uint64_t usize64;
    uint64_t csize64;
    uint64_t lho64;
    uint32_t dstart64 = 0;
    char clean[256];
    char rel[384];
    size_t ep = 0;
    const unsigned char *z64d = NULL;
    size_t z64sz = 0;
    int has_aes = 0;
    int z64_bad = 0;
    int is_dir = 0;
    int local_ok = 0;
    int local_enc = 0;
    int local_unsup = 0;
    long long data_off = 0;
    int encrypted = 0;
    int unsupported = 0;
    int is_pkg;
    rar_pkg_info cand;
    zip_arc_entry ent;

    if(zc_read(&zr, hdr, 46) != 0 || le32(hdr) != ZIP_CDIR_SIG) {
      ZIP_PICK_FAIL("ZIP 中央目录项损坏");
    }
    flags = le16(hdr + 8);
    method = le16(hdr + 10);
    crc32 = le32(hdr + 16);
    csize32 = le32(hdr + 20);
    usize32 = le32(hdr + 24);
    fn_len = le16(hdr + 28);
    ex_len = le16(hdr + 30);
    cm_len = le16(hdr + 32);
    disk32 = le16(hdr + 34);
    lho32 = le32(hdr + 42);
    if((size_t)fn_len + (size_t)ex_len > 131072u ||
       zc_read(&zr, ebuf, (size_t)fn_len + (size_t)ex_len) != 0 ||
       (cm_len > 0 && zc_read(&zr, NULL, cm_len) != 0)) {
      ZIP_PICK_FAIL("ZIP 目录项字段不完整");
    }
    if(fn_len == 0 ||
       sanitize_rel_path(ebuf, fn_len, rel, sizeof(rel), &is_dir) != 0) {
      continue; /* 空名/危险路径条目直接忽略 */
    }

    usize64 = usize32;
    csize64 = csize32;
    lho64 = lho32;
    while(ep + 4 <= (size_t)ex_len) {
      uint16_t eid = le16(ebuf + fn_len + ep);
      uint16_t esz = le16(ebuf + fn_len + ep + 2);

      if((size_t)esz > (size_t)ex_len - ep - 4) {
        break;
      }
      if(eid == 0x9901u) {
        has_aes = 1;
      } else if(eid == 0x0001u) {
        z64d = ebuf + fn_len + ep + 4;
        z64sz = esz;
      }
      ep += (size_t)esz + 4;
    }
    if(usize32 == 0xffffffffu || csize32 == 0xffffffffu ||
       lho32 == 0xffffffffu || disk32 == 0xffffu) {
      size_t zp = 0;

      if(!z64d) {
        z64_bad = 1;
      } else {
        if(usize32 == 0xffffffffu) {
          if(z64sz - zp < 8) {
            z64_bad = 1;
          } else {
            usize64 = le64(z64d + zp);
            zp += 8;
          }
        }
        if(!z64_bad && csize32 == 0xffffffffu) {
          if(z64sz - zp < 8) {
            z64_bad = 1;
          } else {
            csize64 = le64(z64d + zp);
            zp += 8;
          }
        }
        if(!z64_bad && lho32 == 0xffffffffu) {
          if(z64sz - zp < 8) {
            z64_bad = 1;
          } else {
            lho64 = le64(z64d + zp);
            zp += 8;
          }
        }
        if(!z64_bad && disk32 == 0xffffu) {
          if(z64sz - zp < 4) {
            z64_bad = 1;
          } else {
            dstart64 = le32(z64d + zp);
            zp += 4;
          }
        }
      }
    }
    if(z64_bad) {
      ZIP_PICK_FAIL("ZIP64 扩展字段缺失或长度不足");
    }

    encrypted = ((flags & 1u) || method == 99 || (flags & 0x40u) ||
                 has_aes) ? 1 : 0;
    unsupported = (method != 0 && method != 8) ? 1 : 0;

    clean_basename((const char *)ebuf, fn_len, clean, sizeof(clean));
    is_pkg = !is_dir && is_pkg_bytes(clean, strlen(clean));

    /* 读局部头求数据起点：目标 pkg 必须能读，其他条目读不到就只跳过该项 */
    if(!is_dir) {
      if(usize64 > 0x7fffffffffffffffULL ||
         csize64 > 0x7fffffffffffffffULL ||
         lho64 >= (uint64_t)file_size ||
         lho64 > (uint64_t)(file_size - 30)) {
        if(is_pkg) {
          unsupported = 1;
        }
      } else {
        unsigned char lh[30];
        uint16_t lfn;
        uint16_t lex;
        uint64_t doff;

        if(rd(ctx, (long long)lho64, 30, lh) != 0) {
          /* 读取失败可能是瞬态网络错误：整包扫描失败让上层重试/暂停，
           * 不把某个文件悄悄漏掉。 */
          ZIP_PICK_FAIL("ZIP 局部文件头读取失败");
        } else if(le32(lh) != ZIP_LFH_SIG) {
          if(is_pkg) {
            ZIP_PICK_FAIL("ZIP 局部文件头读取失败");
          }
        } else {
          lfn = le16(lh + 26);
          lex = le16(lh + 28);
          doff = lho64 + 30ULL + lfn + lex;
          local_enc = (le16(lh + 6) & 1u) ? 1 : 0;
          if(local_enc || le16(lh + 8) != method) {
            local_unsup = 1;
          } else if(method == 0 && csize64 != usize64) {
            local_unsup = 1;
          } else if(doff > (uint64_t)file_size ||
                    csize64 > (uint64_t)file_size - doff) {
            local_unsup = 1;
          } else {
            data_off = (long long)doff;
            local_ok = 1;
          }
        }
      }
    }
    if(encrypted || local_enc) {
      encrypted = 1;
    }
    if(local_unsup) {
      unsupported = 1;
    }

    memset(&cand, 0, sizeof(cand));
    cand.format = 0;
    cand.solid = 0;
    cand.method = (int)method;
    cand.encrypted = encrypted;
    cand.split = (disk32 != 0 || dstart64 != 0) ? 1 : 0;
    cand.unsupported = unsupported;
    cand.pkg_size = usize64 <= (uint64_t)0x7fffffffffffffffULL
                      ? (long long)usize64 : 0;
    cand.pack_size = csize64 <= (uint64_t)0x7fffffffffffffffULL
                       ? (long long)csize64 : 0;
    cand.crc32 = crc32;
    cand.has_crc = crc32 != 0 ? 1 : 0;
    snprintf(cand.pkg_name, sizeof(cand.pkg_name), "%s", clean);
    snprintf(cand.pkg_rel, sizeof(cand.pkg_rel), "%s", rel);
    if(local_ok) {
      cand.data_off = data_off;
    } else if(!is_dir) {
      cand.unsupported = 1;
    }
    if(is_pkg && (usize64 == 0 || csize64 == 0)) {
      cand.unsupported = 1;
      cand.pkg_size = 0;
      cand.pack_size = 0;
    }

    if(need_list) {
      memset(&ent, 0, sizeof(ent));
      snprintf(ent.rel, sizeof(ent.rel), "%s", rel);
      ent.is_dir = is_dir;
      ent.method = (int)method;
      ent.pack_size = cand.pack_size;
      ent.file_size = cand.pkg_size;
      ent.crc32 = crc32;
      ent.has_crc = crc32 != 0 ? 1 : 0;
      ent.encrypted = encrypted;
      ent.unsupported = cand.unsupported;
      if(!is_dir && local_ok) {
        ent.data_off = data_off;
      } else if(!is_dir) {
        ent.unsupported = 1;
      }
      if(is_dir || local_ok || is_pkg) {
        if(nlist >= ZIP_ARC_MAX_ENTRIES) {
          ZIP_PICK_FAIL("ZIP 包内条目数量过多（超过 4096），不支持");
        }
        if(nlist == clist) {
          int ncap = clist ? clist * 2 : 64;
          zip_arc_entry *nl;

          if(ncap > ZIP_ARC_MAX_ENTRIES) {
            ncap = ZIP_ARC_MAX_ENTRIES;
          }
          nl = (zip_arc_entry *)realloc(list, (size_t)ncap * sizeof(*list));
          if(!nl) {
            ZIP_PICK_FAIL("内存不足（ZIP 条目表）");
          }
          list = nl;
          clist = ncap;
        }
        list[nlist++] = ent;
      }
    }

    if(is_pkg) {
      found_any = 1;
      if(!have_best || cand.pkg_size > pick.pkg_size) {
        pick = cand;
        have_best = 1;
      }
    }
  }

  if(!found_any) {
    set_reason(RAR_SCAN_NO, reason, reason_cap,
               "压缩包内没有找到 .pkg/.fpkg");
    res = RAR_PICK_NOPKG;
    goto out;
  }
  *best = pick;
  if(need_list) {
    if(nlist > 1) {
      qsort(list, (size_t)nlist, sizeof(*list), zip_entry_cmp);
    }
    *out_entries = list;
    *out_count = nlist;
    list = NULL;
  }
  res = RAR_PICK_OK;

out:
  if(list) {
    free(list);
  }
  free(tbuf);
  free(ebuf);
  free(cd_buf);
#undef ZIP_PICK_FAIL
  return res;
}

/* 0.26.0：分卷 ZIP 下载前加密预检（WinZip 分卷 .z01…+.zip / 数字分卷 .zip.001…）。
 * 只读末卷尾部：找 EOCD，若中央目录完整落在末卷内（标准布局紧邻 EOCD 之前的
 * cd_size 字节）则扫描全部 CD 项判断是否有加密条目（通用标志位 bit0/bit6、
 * 压缩方式 99 或 AES extra 0x9901）。返回 1 已判定（*encrypted 0/1）；0 无法
 * 判定（非 ZIP/zip64/中央目录跨卷/损坏，reason 说明）；-1 读取失败。 */
int
zip_split_tail_encrypted(zip_range_read_fn rd, void *ctx,
                         long long end_vol_size, int *encrypted, char *reason,
                         size_t reason_cap) {
  const size_t TAIL_CAP = 22u + 65535u;
  unsigned char *tbuf = NULL;
  unsigned char *cd = NULL;
  long long tail_off;
  size_t tlen;
  long long epos = -1;
  long long epass2 = -1;
  long long eocd_abs;
  uint64_t tot;
  uint64_t cs;
  uint64_t k;
  size_t p;
  int enc = 0;

  if(reason && reason_cap) {
    reason[0] = 0;
  }
  if(encrypted) {
    *encrypted = 0;
  }
  if(!rd || !encrypted || end_vol_size < 22) {
    return set_reason(0, reason, reason_cap, "末卷太小，不是 ZIP");
  }
  tlen = (end_vol_size < (long long)TAIL_CAP) ? (size_t)end_vol_size : TAIL_CAP;
  tail_off = end_vol_size - (long long)tlen;
  tbuf = (unsigned char *)malloc(tlen);
  if(!tbuf) {
    return set_reason(0, reason, reason_cap, "内存不足");
  }
  if(rd(ctx, tail_off, tlen, tbuf) != 0) {
    free(tbuf);
    return set_reason(-1, reason, reason_cap, "读取末卷尾部失败");
  }
  for(long long i = (long long)tlen - 22; i >= 0; i--) {
    uint32_t sig = le32(tbuf + i);
    size_t clen;

    if(sig != ZIP_EOCD_SIG) {
      continue;
    }
    clen = le16(tbuf + i + 20);
    if(i + 22 + (long long)clen == (long long)tlen) {
      epos = i;
      break;
    }
    if(epass2 < 0 && i + 22 + (long long)clen <= (long long)tlen) {
      epass2 = i;
    }
  }
  if(epos < 0) {
    epos = epass2;
  }
  if(epos < 0) {
    free(tbuf);
    return set_reason(0, reason, reason_cap, "未找到 ZIP 结束记录");
  }
  {
    const unsigned char *e = tbuf + epos;
    uint32_t tot16 = le16(e + 10);
    uint32_t cs32 = le32(e + 12);
    uint32_t co32 = le32(e + 16);

    if(tot16 == 0xffffu || cs32 == 0xffffffffu || co32 == 0xffffffffu) {
      free(tbuf);
      return set_reason(0, reason, reason_cap, "ZIP64 分卷跳过加密预检");
    }
    tot = tot16;
    cs = cs32;
  }
  if(tot == 0 || cs == 0) {
    free(tbuf);
    return set_reason(0, reason, reason_cap, "中央目录为空");
  }
  if(cs > (4ULL << 20)) {
    free(tbuf);
    return set_reason(0, reason, reason_cap, "中央目录过大，跳过加密预检");
  }
  eocd_abs = tail_off + epos;
  if((uint64_t)eocd_abs < cs) {
    free(tbuf);
    return set_reason(0, reason, reason_cap, "中央目录跨卷，跳过加密预检");
  }
  free(tbuf);
  cd = (unsigned char *)malloc((size_t)cs);
  if(!cd) {
    return set_reason(0, reason, reason_cap, "内存不足");
  }
  if(rd(ctx, eocd_abs - (long long)cs, (size_t)cs, cd) != 0) {
    free(cd);
    return set_reason(-1, reason, reason_cap, "读取中央目录失败");
  }
  p = 0;
  for(k = 0; k < tot; k++) {
    const unsigned char *h;
    uint16_t flags;
    uint16_t method;
    size_t fn_len;
    size_t ex_len;
    size_t cm_len;
    size_t rec_len;
    size_t ep;
    int has_aes = 0;

    if(p + 46 > (size_t)cs || le32(cd + p) != ZIP_CDIR_SIG) {
      free(cd);
      return set_reason(0, reason, reason_cap, "中央目录项损坏");
    }
    h = cd + p;
    flags = le16(h + 8);
    method = le16(h + 10);
    fn_len = le16(h + 28);
    ex_len = le16(h + 30);
    cm_len = le16(h + 32);
    rec_len = 46 + fn_len + ex_len + cm_len;
    if(rec_len > (size_t)cs - p) {
      free(cd);
      return set_reason(0, reason, reason_cap, "中央目录项字段不完整");
    }
    ep = 0;
    while(ep + 4 <= ex_len) {
      const unsigned char *xb = h + 46 + fn_len;
      uint16_t eid = le16(xb + ep);
      uint16_t esz = le16(xb + ep + 2);

      if((size_t)esz > ex_len - ep - 4) {
        break;
      }
      if(eid == 0x9901u) {
        has_aes = 1;
      }
      ep += (size_t)esz + 4;
    }
    /* 目录条目不算加密内容 */
    if(!(fn_len > 0 && h[46 + fn_len - 1] == '/') &&
       ((flags & 1u) || (flags & 0x40u) || method == 99 || has_aes)) {
      enc = 1;
    }
    p += rec_len;
  }
  free(cd);
  *encrypted = enc;
  return 1;
}

/* --------------------------------------------------- Path B 流式解压 -- */

#define RAR_RING_BYTES (16u * 1024u * 1024u)
#define RAR_BOUNCE_BYTES (256u * 1024u)

typedef struct {
  /* 配置与外部状态 */
  rar_stream_req req;
  rar_http_fn http_fn;
  rar_inst_hooks inst;
  rar_stream_req pub; /* 传给网络线程读取的不可变副本 */

  /* 环形缓冲（mutex 保护） */
  pthread_mutex_t lock;
  pthread_cond_t cond;
  unsigned char *buf;
  size_t cap;
  size_t rpos; /* 单调递增读位置（取模索引） */
  size_t wpos;
  size_t used;
  unsigned char *bounce;

  volatile int net_stop; /* 解压端要求网络线程立刻停止（完成/失败/暂停/取消） */
  int net_eof;      /* 网络线程已结束 */
  int net_err;      /* 网络传输层出错（非 stop_net 引起的失败） */
  char net_err_str[220];

  /* 多连接压缩段缓存（仅 net_multi_main 生命周期内有效，退出前全部回收） */
  int seg_fd;
  long long *blk_got;
  long long seg_contig;      /* 已连续就绪字节数（相对 net_fetch_off） */
  long long seg_next_chunk;  /* atomic：下一个待领取 HTTP Range 分块序号 */
  long long seg_chunk_sz;
  int seg_nchunks;
  int seg_nblk;
  int seg_active;
  char seg_tmp[1024];

  /* 解压侧状态 */
  int fd;
  char tmp_path[1024];
  char final_path[1024];
  char req_name[256];
  int began;        /* inst_stream_begin 已成功，失败时需要 abort */
} rar_src;

static rar_http_fn g_test_http = NULL;
static rar_inst_hooks g_test_inst;
static int g_test_inst_set = 0;

void
rar_stream_set_test_hooks(rar_http_fn http_fn, const rar_inst_hooks *inst) {
  g_test_http = http_fn;
  if(inst) {
    g_test_inst = *inst;
    g_test_inst_set = 1;
  } else {
    memset(&g_test_inst, 0, sizeof(g_test_inst));
    g_test_inst_set = 0;
  }
}

static void
now_plus_ms(struct timespec *ts, long ms) {
  struct timeval tv;

  gettimeofday(&tv, NULL);
  ts->tv_sec = tv.tv_sec + (time_t)((tv.tv_usec + ms * 1000L) / 1000000L);
  ts->tv_nsec = (long)(((tv.tv_usec + ms * 1000L) % 1000000L) * 1000L);
}

static int
io_begin(int task_id, const char *path, const char *name, long long total,
         char *err, size_t cap) {
  return inst_stream_begin(task_id, path, name, total, NULL, NULL, 0, err, cap);
}

static void
io_mark(int task_id, long long old_pos, long long new_pos) {
  inst_stream_mark(task_id, old_pos, new_pos);
}

static void
io_done(int task_id) {
  inst_stream_done(task_id);
}

static void
io_abort(int task_id, const char *why) {
  inst_stream_abort(task_id, why);
}

static int
ring_wait_aborted(const rar_src *s) {
  /* dl_pause 同时置 pause=1 和 cancel=1：必须先判 pause。 */
  if(s->req.pause && *s->req.pause) {
    return 1;
  }
  return (s->req.cancel && *s->req.cancel) ? 2 : 0;
}

static int
net_write_cb(void *ctx, const void *data, size_t len) {
  rar_src *s = (rar_src *)ctx;
  const unsigned char *p = (const unsigned char *)data;

  if(s->net_stop || ring_wait_aborted(s)) {
    return -1;
  }
  pthread_mutex_lock(&s->lock);
  while(len > 0) {
    size_t idx = s->wpos % s->cap;
    size_t contig = s->cap - idx;
    size_t freeb = s->cap - s->used;
    size_t n = len;

    while(freeb == 0) {
      struct timespec ts;

      if(s->net_stop || ring_wait_aborted(s)) {
        pthread_mutex_unlock(&s->lock);
        return -1;
      }
      now_plus_ms(&ts, 200);
      (void)pthread_cond_timedwait(&s->cond, &s->lock, &ts);
      freeb = s->cap - s->used;
      idx = s->wpos % s->cap;
      contig = s->cap - idx;
    }
    if(n > contig) {
      n = contig;
    }
    if(n > freeb) {
      n = freeb;
    }
    memcpy(s->buf + idx, p, n);
    s->wpos += n;
    s->used += n;
    p += n;
    len -= n;
    freeb -= n;
    if(s->req.net_done) {
      __atomic_fetch_add(s->req.net_done, (long long)n, __ATOMIC_RELAXED);
    }
    pthread_cond_broadcast(&s->cond);
  }
  pthread_mutex_unlock(&s->lock);
  return 0;
}

static int pwrite_all(int fd, const void *buf, size_t len, long long off);

/* 只有 net_multi_main 的 feeder 单线程会对 seg_fd 调 fd_pread，与 worker 的
 * 按偏移 pwrite 互不冲突；非 Windows 直接用 POSIX pread。 */
static ssize_t
fd_pread(int fd, void *buf, size_t len, long long off) {
#ifdef _WIN32
  ssize_t n;

  pthread_mutex_lock(&g_win_io_lock);
  n = (_lseeki64(fd, (__int64)off, SEEK_SET) == -1)
          ? -1 : (ssize_t)_read(fd, buf, (unsigned int)len);
  pthread_mutex_unlock(&g_win_io_lock);
  return n;
#else
  return pread(fd, buf, len, (off_t)off);
#endif
}

/* 多连接分段拉取：K 个固定分块放入原子队列，nconn 个 worker 动态领取，
 * 避免某个慢连接拖住整段尾部。所有分块写入同一个本地临时缓存文件，
 * 本线程（net_thread_main）只按 1 MiB 粒度的连续就绪前缀顺序读出来推入
 * 原有 16 MiB 环形缓冲——因此 libarchive / tinfl 看到的仍是一条严格顺序、
 * 字节完全一致的流。所有 worker 都在本线程返回前 join 完毕，不会遗留
 * 访问栈上 rar_src 的游离线程。 */
#define SEG_CHUNK_BYTES (16LL * 1024 * 1024)
#define SEG_BLK_BYTES   (1024LL * 1024)

typedef struct {
  rar_src *s;
  long long start;
  long long pos;
  long long limit;
} seg_wr_ctx;

static void
seg_mark_net_err(rar_src *s, const char *msg) {
  pthread_mutex_lock(&s->lock);
  if(!s->net_err) {
    s->net_err = 1;
    snprintf(s->net_err_str, sizeof(s->net_err_str), "%s",
             msg ? msg : "网络连接中断");
  }
  __atomic_store_n(&s->net_stop, 1, __ATOMIC_RELAXED);
  pthread_cond_broadcast(&s->cond);
  pthread_mutex_unlock(&s->lock);
}

static void
seg_advance_contig_locked(rar_src *s) {
  long long b = s->seg_contig / SEG_BLK_BYTES;

  while(b < s->seg_nblk) {
    long long bstart = b * SEG_BLK_BYTES;
    long long bend = bstart + SEG_BLK_BYTES;

    if(bend > s->pub.net_fetch_bytes) {
      bend = s->pub.net_fetch_bytes;
    }
    if(s->blk_got[b] < bend - bstart) {
      break;
    }
    b++;
  }
  s->seg_contig = (b >= s->seg_nblk) ? s->pub.net_fetch_bytes
                                     : b * SEG_BLK_BYTES;
}

static int
seg_range_write(void *ctx, const void *data, size_t len) {
  seg_wr_ctx *w = (seg_wr_ctx *)ctx;
  rar_src *s = w->s;
  long long off = w->start + w->pos;
  long long end = off + (long long)len;

  if(s->net_stop || ring_wait_aborted(s)) {
    return -1;
  }
  /* 防服务端不按请求多发字节：越界直接判失败，不污染相邻分段区间 */
  if(w->pos > w->limit || len > (size_t)(w->limit - w->pos)) {
    return -1;
  }
  if(pwrite_all(s->seg_fd, data, len, off) != 0) {
    seg_mark_net_err(s, "写入压缩缓存临时文件失败");
    return -1;
  }
  w->pos += (long long)len;

  pthread_mutex_lock(&s->lock);
  {
    long long p = off;

    while(p < end) {
      long long b = p / SEG_BLK_BYTES;
      long long bend = (b + 1) * SEG_BLK_BYTES;

      if(bend > end) {
        bend = end;
      }
      if(b < s->seg_nblk) {
        s->blk_got[b] += bend - p;
      }
      p = bend;
    }
  }
  seg_advance_contig_locked(s);
  pthread_cond_broadcast(&s->cond);
  pthread_mutex_unlock(&s->lock);
  return 0;
}

static void *
seg_worker_main(void *arg) {
  seg_wr_ctx *w = (seg_wr_ctx *)arg;
  rar_src *s = w->s;

  while(!s->net_stop && !ring_wait_aborted(s)) {
    long long idx = __atomic_fetch_add(&s->seg_next_chunk, 1, __ATOMIC_RELAXED);
    long long off;
    long long len;
    http_req hreq;
    http_result res;
    int rc;
    char msg[200];

    if(idx >= s->seg_nchunks) {
      break;
    }
    off = idx * s->seg_chunk_sz;
    len = s->pub.net_fetch_bytes - off;
    if(len > s->seg_chunk_sz) {
      len = s->seg_chunk_sz;
    }

    memset(&hreq, 0, sizeof(hreq));
    memset(&res, 0, sizeof(res));
    hreq.url = s->pub.url;
    hreq.extra_headers = s->pub.extra_headers;
    hreq.user_agent = s->pub.user_agent;
    hreq.range_from = s->pub.net_fetch_off + off;
    hreq.range_end = s->pub.net_fetch_off + off + len - 1;
    hreq.write = seg_range_write;
    hreq.write_ctx = w;
    hreq.abort = s->pub.cancel ? (volatile int *)s->pub.cancel : NULL;
    hreq.abort_group = &s->net_stop;
    hreq.timeout_ms = 15000;
    hreq.read_ms = s->pub.read_ms > 0 ? s->pub.read_ms : 30000;
    hreq.max_redirects = 5;

    w->start = off;
    w->pos = 0;
    w->limit = len;
    rc = s->http_fn(&hreq, &res);

    if(s->net_stop || ring_wait_aborted(s)) {
      break;
    }
    if(rc != 0 || res.status != 206 || w->pos != len) {
      if(rc == 0 && res.status == 200) {
        snprintf(msg, sizeof(msg), "服务器未按 Range 返回（HTTP 200）");
      } else if(res.err[0]) {
        snprintf(msg, sizeof(msg), "%.180s", res.err);
      } else if(res.status == 206) {
        snprintf(msg, sizeof(msg), "分段数据不完整（实收 %lld，应为 %lld）",
                 w->pos, len);
      } else if(res.status) {
        snprintf(msg, sizeof(msg), "HTTP %d", res.status);
      } else {
        snprintf(msg, sizeof(msg), "网络连接中断");
      }
      seg_mark_net_err(s, msg);
      break;
    }
  }

  pthread_mutex_lock(&s->lock);
  s->seg_active--;
  pthread_cond_broadcast(&s->cond);
  pthread_mutex_unlock(&s->lock);
  return NULL;
}

static void
net_multi_cleanup(rar_src *s, unsigned char *fbuf) {
  if(s->seg_fd >= 0) {
    close(s->seg_fd);
    s->seg_fd = -1;
  }
  if(s->seg_tmp[0]) {
    unlink(s->seg_tmp);
    s->seg_tmp[0] = 0;
  }
  free(s->blk_got);
  s->blk_got = NULL;
  free(fbuf);
}

/* 返回 0：多连接流程已运行并结束（net_eof / net_err / net_stop 已就绪）；
 * -1：缓存文件或 worker 线程没能建起来，调用方回退原单连接下载。 */
static int
net_multi_main(rar_src *s) {
  pthread_t ths[8];
  seg_wr_ctx wargs[8];
  int spawned = 0;
  int nconn = s->pub.net_conns;
  long long total = s->pub.net_fetch_bytes;
  unsigned char *fbuf;
  long long feed_pos = 0;

  s->seg_fd = -1;
  s->seg_contig = 0;
  s->seg_next_chunk = 0;
  s->seg_active = 0;
  if(nconn > 8) {
    nconn = 8;
  }
  if(nconn < 2 || total <= 0) {
    return -1;
  }
  s->seg_chunk_sz = SEG_CHUNK_BYTES;
  s->seg_nchunks = (int)((total + s->seg_chunk_sz - 1) / s->seg_chunk_sz);
  s->seg_nblk = (int)((total + SEG_BLK_BYTES - 1) / SEG_BLK_BYTES);
  if(s->seg_nchunks <= 0 || s->seg_nblk <= 0) {
    return -1;
  }

  fbuf = (unsigned char *)malloc(RAR_BOUNCE_BYTES);
  s->blk_got = (long long *)calloc((size_t)s->seg_nblk, sizeof(long long));
  snprintf(s->seg_tmp, sizeof(s->seg_tmp), "%s/.pandl-rseg-%d.tmp",
           s->pub.out_dir, s->pub.task_id);
  unlink(s->seg_tmp);
  s->seg_fd = open(s->seg_tmp, O_RDWR | O_CREAT | O_TRUNC | O_BINARY, 0777);
  if(s->seg_fd >= 0) {
    fchmod(s->seg_fd, 0777);
  }
  if(!fbuf || !s->blk_got || s->seg_fd < 0) {
    net_multi_cleanup(s, fbuf);
    return -1;
  }

  /* 持锁批量创建：worker 结束时也要拿这把锁减 seg_active，杜绝创建途中
   * seg_active 出现短暂为 0 的假完成窗口。 */
  pthread_mutex_lock(&s->lock);
  for(int i = 0; i < nconn; i++) {
    wargs[i].s = s;
    wargs[i].start = 0;
    wargs[i].pos = 0;
    wargs[i].limit = 0;
    if(pthread_create(&ths[i], NULL, seg_worker_main, &wargs[i]) != 0) {
      break;
    }
    s->seg_active++;
    spawned++;
  }
  pthread_mutex_unlock(&s->lock);
  if(spawned == 0) {
    net_multi_cleanup(s, fbuf);
    return -1;
  }
  boot_trace("压缩流多连接预取: 已启动（%d 线程，%lld 字节跨度，临时缓存解压完即删）",
             spawned, total);

  for(;;) {
    long long avail_end;
    int active;
    size_t want;
    ssize_t nr;

    if(s->net_stop || ring_wait_aborted(s)) {
      break;
    }
    pthread_mutex_lock(&s->lock);
    avail_end = s->seg_contig;
    active = s->seg_active;
    if(feed_pos >= avail_end) {
      struct timespec ts;

      if(active > 0 && !s->net_stop && !ring_wait_aborted(s)) {
        now_plus_ms(&ts, 100);
        (void)pthread_cond_timedwait(&s->cond, &s->lock, &ts);
      }
      pthread_mutex_unlock(&s->lock);
      if(active == 0) {
        if(feed_pos < total && !s->net_stop && !ring_wait_aborted(s)) {
          seg_mark_net_err(s, "压缩数据分段提前结束");
        }
        break;
      }
      continue;
    }
    pthread_mutex_unlock(&s->lock);

    want = (size_t)(avail_end - feed_pos);
    if(want > RAR_BOUNCE_BYTES) {
      want = RAR_BOUNCE_BYTES;
    }
    nr = fd_pread(s->seg_fd, fbuf, want, feed_pos);
    if(nr < 0) {
      if(errno == EINTR) {
        continue;
      }
      seg_mark_net_err(s, "读取压缩缓存临时文件失败");
      break;
    }
    if(nr == 0 || net_write_cb(s, fbuf, (size_t)nr) != 0) {
      break;
    }
    feed_pos += (long long)nr;
  }

  /* 正常喂完全部字节时不置 net_stop，让解压端把环形缓冲剩余数据读完再 EOF；
   * 出错/提前完成/暂停取消则先置 net_stop 中止仍在飞的 HTTP 请求。 */
  if(feed_pos < total || s->net_err || ring_wait_aborted(s)) {
    __atomic_store_n(&s->net_stop, 1, __ATOMIC_RELAXED);
  }
  for(int i = 0; i < spawned; i++) {
    pthread_join(ths[i], NULL);
  }
  net_multi_cleanup(s, fbuf);

  pthread_mutex_lock(&s->lock);
  s->net_eof = 1;
  pthread_cond_broadcast(&s->cond);
  pthread_mutex_unlock(&s->lock);
  return 0;
}

static void *
net_thread_main(void *arg) {
  rar_src *s = (rar_src *)arg;

  if(s->pub.net_conns > 1 && s->pub.net_fetch_bytes > 0 &&
     net_multi_main(s) == 0) {
    return NULL;
  }
  http_req hreq;
  http_result res;
  int rc;

  memset(&hreq, 0, sizeof(hreq));
  memset(&res, 0, sizeof(res));
  hreq.url = s->pub.url;
  hreq.extra_headers = s->pub.extra_headers;
  hreq.user_agent = s->pub.user_agent;
  hreq.write = net_write_cb;
  hreq.write_ctx = s;
  hreq.abort = s->pub.cancel ? (volatile int *)s->pub.cancel : NULL;
  hreq.abort_group = &s->net_stop;
  hreq.timeout_ms = 15000;
  hreq.read_ms = s->pub.read_ms > 0 ? s->pub.read_ms : 30000;
  hreq.max_redirects = 5;
  if(s->pub.start_off > 0 || s->pub.pack_bytes > 0) {
    hreq.range_from = s->pub.start_off;
    if(s->pub.pack_bytes > 0) {
      hreq.range_end = s->pub.start_off + s->pub.pack_bytes - 1;
    }
  }

  rc = s->http_fn(&hreq, &res);

  pthread_mutex_lock(&s->lock);
  s->net_eof = 1;
  if(!s->net_stop) {
    int ranged = (hreq.range_from > 0 || hreq.range_end > 0);

    if(rc != 0 || (res.status != 200 && res.status != 206) ||
       (ranged && res.status != 206)) {
      s->net_err = 1;
      if(ranged && rc == 0 && res.status == 200) {
        snprintf(s->net_err_str, sizeof(s->net_err_str),
                 "服务器未按 Range 返回（HTTP 200）");
      } else if(res.err[0]) {
        snprintf(s->net_err_str, sizeof(s->net_err_str), "%s", res.err);
      } else if(res.status) {
        snprintf(s->net_err_str, sizeof(s->net_err_str), "HTTP %d", res.status);
      } else {
        snprintf(s->net_err_str, sizeof(s->net_err_str), "网络连接中断");
      }
    }
  }
  pthread_cond_broadcast(&s->cond);
  pthread_mutex_unlock(&s->lock);
  return NULL;
}

static la_ssize_t
la_read_cb(struct archive *a, void *client_data, const void **buffer) {
  rar_src *s = (rar_src *)client_data;
  size_t n;
  size_t idx;
  size_t contig;

  (void)a;
  pthread_mutex_lock(&s->lock);
  for(;;) {

    if(s->net_stop || ring_wait_aborted(s)) {
      pthread_mutex_unlock(&s->lock);
      return -1;
    }
    if(s->used > 0) {
      break;
    }
    if(s->net_eof) {
      pthread_mutex_unlock(&s->lock);
      return 0; /* EOF：若网络出错，libarchive 会报截断，外层按 net_err 归类 */
    }
    {
      struct timespec ts;

      now_plus_ms(&ts, 200);
      (void)pthread_cond_timedwait(&s->cond, &s->lock, &ts);
    }
  }
  idx = s->rpos % s->cap;
  contig = s->cap - idx;
  n = s->used;
  if(n > contig) {
    n = contig;
  }
  if(n > RAR_BOUNCE_BYTES) {
    n = RAR_BOUNCE_BYTES;
  }
  memcpy(s->bounce, s->buf + idx, n);
  s->rpos += n;
  s->used -= n;
  pthread_cond_broadcast(&s->cond);
  pthread_mutex_unlock(&s->lock);

  *buffer = s->bounce;
  return (la_ssize_t)n;
}

static int
la_close_cb(struct archive *a, void *client_data) {
  (void)a;
  (void)client_data;
  return ARCHIVE_OK;
}

/* 阻塞从环形缓冲读最多 want 字节到 dst：>0 实际读到字节数，0 对端已正常 EOF，
 * -1 被暂停/取消/stop 打断。 */
static int
ring_read_chunk(rar_src *s, unsigned char *dst, size_t want) {
  size_t n;
  size_t idx;
  size_t contig;

  pthread_mutex_lock(&s->lock);
  for(;;) {
    if(s->net_stop || ring_wait_aborted(s)) {
      pthread_mutex_unlock(&s->lock);
      return -1;
    }
    if(s->used > 0) {
      break;
    }
    if(s->net_eof) {
      pthread_mutex_unlock(&s->lock);
      return 0;
    }
    {
      struct timespec ts;

      now_plus_ms(&ts, 200);
      (void)pthread_cond_timedwait(&s->cond, &s->lock, &ts);
    }
  }
  idx = s->rpos % s->cap;
  contig = s->cap - idx;
  n = s->used;
  if(n > contig) {
    n = contig;
  }
  if(n > want) {
    n = want;
  }
  memcpy(dst, s->buf + idx, n);
  s->rpos += n;
  s->used -= n;
  pthread_cond_broadcast(&s->cond);
  pthread_mutex_unlock(&s->lock);
  return (int)n;
}

static int
pwrite_all(int fd, const void *buf, size_t len, long long off) {
  const char *p = (const char *)buf;

  while(len > 0) {
    ssize_t w = pwrite(fd, p, len, (off_t)off);

    if(w < 0) {
      if(errno == EINTR) {
        continue;
      }
      return -1;
    }
    if(w == 0) {
      return -1;
    }
    p += w;
    len -= (size_t)w;
    off += (long long)w;
  }
  return 0;
}


static void
net_stop_join(rar_src *s, pthread_t th, int started) {
  pthread_mutex_lock(&s->lock);
  __atomic_store_n(&s->net_stop, 1, __ATOMIC_RELAXED);
  pthread_cond_broadcast(&s->cond);
  pthread_mutex_unlock(&s->lock);
  if(started) {
    pthread_join(th, NULL);
  }
}

static void
src_release(rar_src *s, struct archive *a) {
  if(a) {
    archive_read_free(a);
  }
  if(s->fd >= 0) {
    close(s->fd);
    s->fd = -1;
  }
  if(s->seg_fd >= 0) {
    close(s->seg_fd);
    s->seg_fd = -1;
  }
  if(s->seg_tmp[0]) {
    unlink(s->seg_tmp);
    s->seg_tmp[0] = 0;
  }
  free(s->blk_got);
  s->blk_got = NULL;
  free(s->bounce);
  free(s->buf);
  pthread_cond_destroy(&s->cond);
  pthread_mutex_destroy(&s->lock);
}

static int
fail_run(rar_src *s, pthread_t th, int started, struct archive *a, int rc,
         const char *why, const char *detail, char *err, size_t errcap) {
  char short_why[160];

  snprintf(short_why, sizeof(short_why), "%s", why ? why : "流式解压中断");
  /* 先通知安装侧放弃，再停网络、回收线程、删半成品临时文件。 */
  if(s->began) {
    s->inst.abort(s->req.task_id, short_why);
    s->began = 0;
  }
  net_stop_join(s, th, started);
  if(s->fd >= 0) {
    close(s->fd);
    s->fd = -1;
  }
  if(s->tmp_path[0]) {
    unlink(s->tmp_path);
  }
  src_release(s, a);
  if(err && errcap) {
    if(detail && detail[0]) {
      snprintf(err, errcap, "%s：%s", short_why, detail);
    } else {
      snprintf(err, errcap, "%s", short_why);
    }
  }
  return rc;
}

static int
err_or_cancel(const rar_src *s) {
  if(s->req.pause && *s->req.pause) {
    return RAR_RUN_PAUSED;
  }
  if(s->req.cancel && *s->req.cancel) {
    return RAR_RUN_CANCELED;
  }
  if(s->net_err) {
    return RAR_RUN_NET;
  }
  return 0;
}

/* 从当前 libarchive 条目读出数据写到 final_path（tmp_path 非空时先写临时文件、
 * 校验/落盘后再原子改名）。want_size 必须等于实际解压字节；strict_crc 时校验
 * expected_crc；is_target 且 !extract_only 时调用 inst.begin 并保持 s->began，
 * 由调用方在完成后 done 或失败时 fail_run->abort。失败时自行关闭并删半成品。
 * 返回 RAR_RUN_OK/BEGIN/PAUSED/CANCELED/NET/FORMAT/IO，why/detail 填原因。 */
static int
la_extract_entry(rar_src *s, struct archive *a, struct archive_entry *entry,
                 const char *final_path, const char *tmp_path,
                 long long want_size, int strict_crc, uint32_t expected_crc,
                 int is_target, char *why, size_t whycap, char *detail,
                 size_t detailcap) {
  const void *blk = NULL;
  size_t blksz = 0;
  la_int64_t blkoff = 0;
  long long pos = 0;
  uint32_t tab[256];
  uint32_t run_crc = 0;
  int fd = -1;
  const char *open_path = (tmp_path && tmp_path[0]) ? tmp_path : final_path;
  int drc;

  (void)entry;
  if(why && whycap) {
    why[0] = 0;
  }
  if(detail && detailcap) {
    detail[0] = 0;
  }
#define LA_FAIL_CLEANUP()                                                     \
  do {                                                                        \
    close(fd);                                                                \
    if(s->fd == fd) {                                                         \
      s->fd = -1;                                                             \
    }                                                                         \
    unlink(open_path);                                                        \
  } while(0)

  crc32_table(tab);
  if(want_size < 0) {
    snprintf(why, whycap, "解压条目大小无效");
    return RAR_RUN_FORMAT;
  }
  if(tmp_path && tmp_path[0]) {
    unlink(tmp_path);
  }
  fd = open(open_path, O_RDWR | O_CREAT | O_TRUNC | O_BINARY, 0777);
  if(fd < 0 || fchmod(fd, 0777) != 0 ||
     (want_size > 0 && ftruncate(fd, (off_t)want_size) != 0)) {
    snprintf(detail, detailcap, "%s (%d)", strerror(errno), errno);
    if(fd >= 0) {
      close(fd);
    }
    if(tmp_path && tmp_path[0]) {
      unlink(tmp_path);
    } else {
      unlink(final_path);
    }
    snprintf(why, whycap, "预分配解压文件失败");
    return RAR_RUN_IO;
  }
  if(is_target && !s->req.extract_only) {
    s->fd = fd;
    s->began = s->inst.begin(s->req.task_id, open_path, s->req_name,
                             want_size, why, whycap) == 0;
    if(!s->began) {
      if(!why[0] && detailcap) {
        snprintf(why, whycap, "边下边装启动失败");
      }
      close(fd);
      s->fd = -1;
      unlink(open_path);
      return RAR_RUN_BEGIN;
    }
  }

  while((drc = archive_read_data_block(a, &blk, &blksz, &blkoff)) ==
        ARCHIVE_OK) {
    long long endp;

    if(s->req.pause && *s->req.pause) {
      LA_FAIL_CLEANUP();
      snprintf(why, whycap,
               "已暂停（压缩包流式解压不支持断点，继续将重新下载）");
      return RAR_RUN_PAUSED;
    }
    if(s->req.cancel && *s->req.cancel) {
      LA_FAIL_CLEANUP();
      snprintf(why, whycap, "已取消");
      return RAR_RUN_CANCELED;
    }
    if(blkoff < 0 || blksz > (size_t)0x7fffffff) {
      LA_FAIL_CLEANUP();
      snprintf(why, whycap, "解压数据块偏移异常");
      return RAR_RUN_FORMAT;
    }
    endp = (long long)blkoff + (long long)blksz;
    if(endp > want_size) {
      LA_FAIL_CLEANUP();
      snprintf(why, whycap, "解压字节超出声明大小");
      return RAR_RUN_FORMAT;
    }
    if(pwrite_all(fd, blk, blksz, (long long)blkoff) != 0) {
      snprintf(detail, detailcap, "写入解压文件失败: %s", strerror(errno));
      LA_FAIL_CLEANUP();
      snprintf(why, whycap, "写入解压文件失败");
      return RAR_RUN_IO;
    }
    run_crc = crc32_upd(tab, run_crc, (const unsigned char *)blk, blksz);
    if(endp > pos) {
      if(is_target && !s->req.extract_only) {
        s->inst.mark(s->req.task_id, pos, endp);
      }
      pos = endp;
    }
  }

  if(s->req.pause && *s->req.pause) {
    LA_FAIL_CLEANUP();
    snprintf(why, whycap,
             "已暂停（压缩包流式解压不支持断点，继续将重新下载）");
    return RAR_RUN_PAUSED;
  }
  if(s->req.cancel && *s->req.cancel) {
    LA_FAIL_CLEANUP();
    snprintf(why, whycap, "已取消");
    return RAR_RUN_CANCELED;
  }
  if(s->net_err) {
    LA_FAIL_CLEANUP();
    snprintf(why, whycap, "下载压缩包网络中断");
    snprintf(detail, detailcap, "%s", s->net_err_str);
    return RAR_RUN_NET;
  }
  if(drc != ARCHIVE_EOF) {
    const char *ae = archive_error_string(a);

    snprintf(detail, detailcap, "%s", ae ? ae : "解压数据出错");
    LA_FAIL_CLEANUP();
    snprintf(why, whycap, "RAR 解压失败（包可能损坏）");
    return RAR_RUN_FORMAT;
  }
  if(pos != want_size) {
    snprintf(detail, detailcap, "实解 %lld 字节，应为 %lld 字节", pos,
             want_size);
    LA_FAIL_CLEANUP();
    snprintf(why, whycap, "解压字节数与声明不符");
    return RAR_RUN_FORMAT;
  }
  if(strict_crc && run_crc != expected_crc) {
    snprintf(detail, detailcap, "CRC32 不符（实算 %08x，头记录 %08x）",
             run_crc, expected_crc);
    LA_FAIL_CLEANUP();
    snprintf(why, whycap, "内嵌安装包数据 CRC32 校验失败（包可能损坏）");
    return RAR_RUN_FORMAT;
  }
  if(fsync(fd) != 0) {
    snprintf(detail, detailcap, "落盘失败: %s", strerror(errno));
    LA_FAIL_CLEANUP();
    snprintf(why, whycap, "解压文件落盘失败");
    return RAR_RUN_IO;
  }
  close(fd);
  if(s->fd == fd) {
    s->fd = -1;
  }
  if(tmp_path && tmp_path[0]) {
    unlink(final_path);
    if(rename(tmp_path, final_path) != 0) {
      snprintf(detail, detailcap, "改名为 %s 失败: %s", final_path,
               strerror(errno));
      unlink(tmp_path);
      snprintf(why, whycap, "安装包保存改名失败");
      return RAR_RUN_IO;
    }
    if(s->tmp_path[0] && strcmp(s->tmp_path, tmp_path) == 0) {
      s->tmp_path[0] = 0;
    }
  }
#undef LA_FAIL_CLEANUP
  return RAR_RUN_OK;
}

int
rar_stream_run(const rar_stream_req *req, char *err, size_t errcap) {
  rar_src s;
  pthread_t th;
  int started = 0;
  struct archive *a = NULL;
  rar_inst_hooks def_inst;
  struct archive_entry *entry = NULL;
  int rc;
  int extract_only = 0;
  int extract_all = 0;
  int target_done = 0;
  int extracted = 0;
  char target_name[256];

  if(err && errcap) {
    err[0] = 0;
  }
  target_name[0] = 0;
  memset(&s, 0, sizeof(s));
  pthread_mutex_init(&s.lock, NULL);
  pthread_cond_init(&s.cond, NULL);
  s.fd = -1;
  s.seg_fd = -1;
  def_inst.begin = io_begin;
  def_inst.mark = io_mark;
  def_inst.done = io_done;
  def_inst.abort = io_abort;

  if(!req || !req->url || !req->out_dir || !req->out_dir[0] ||
     req->task_id <= 0) {
    if(err && errcap) {
      snprintf(err, errcap, "RAR 流式参数无效");
    }
    return RAR_RUN_FORMAT;
  }
  s.req = *req;
  s.pub = *req;
  extract_only = req->extract_only ? 1 : 0;
  extract_all = (extract_only && req->extract_all) ? 1 : 0;
  if(req->pkg_name && req->pkg_name[0]) {
    clean_basename(req->pkg_name, strlen(req->pkg_name), target_name,
                   sizeof(target_name));
  }
  if(extract_all && (!req->pkg_rel || !req->pkg_rel[0])) {
    if(err && errcap) {
      snprintf(err, errcap, "RAR 全量解压缺少目标 pkg 相对路径");
    }
    src_release(&s, NULL);
    return RAR_RUN_FORMAT;
  }
  /* RAR 必须从头（压缩包魔数与头块）开始解析：多连接拉取范围只看
   * net_fetch_*，这里清掉 start_off/pack_bytes 防止网络线程跳过 RAR 头。 */
  s.pub.start_off = 0;
  s.pub.pack_bytes = 0;
  s.http_fn = g_test_http ? g_test_http : http_perform;
  s.inst = g_test_inst_set ? g_test_inst : def_inst;

  s.cap = RAR_RING_BYTES;
  s.buf = (unsigned char *)malloc(s.cap);
  s.bounce = (unsigned char *)malloc(RAR_BOUNCE_BYTES);
  if(!s.buf || !s.bounce) {
    src_release(&s, NULL);
    if(err && errcap) {
      snprintf(err, errcap, "内存不足（RAR 流式缓冲）");
    }
    return RAR_RUN_IO;
  }
  if(req->net_done) {
    __atomic_store_n(req->net_done, 0LL, __ATOMIC_RELAXED);
  }

  if(pthread_create(&th, NULL, net_thread_main, &s) != 0) {
    src_release(&s, NULL);
    if(err && errcap) {
      snprintf(err, errcap, "无法创建 RAR 网络下载线程");
    }
    return RAR_RUN_NET;
  }
  started = 1;
  (void)net_stop_join;

  a = archive_read_new();
  if(!a || archive_read_support_filter_none(a) != ARCHIVE_OK ||
     archive_read_support_format_rar(a) != ARCHIVE_OK ||
     archive_read_support_format_rar5(a) != ARCHIVE_OK ||
     archive_read_open(a, &s, NULL, la_read_cb, la_close_cb) != ARCHIVE_OK) {
    const char *ae = a ? archive_error_string(a) : NULL;
    int ab = err_or_cancel(&s);

    if(ab == RAR_RUN_PAUSED) {
      return fail_run(&s, th, started, a, RAR_RUN_PAUSED,
                      "已暂停（压缩包流式解压不支持断点，继续将重新下载）", NULL,
                      err, errcap);
    }
    if(ab == RAR_RUN_CANCELED) {
      return fail_run(&s, th, started, a, RAR_RUN_CANCELED, "已取消", NULL, err,
                      errcap);
    }
    if(ab == RAR_RUN_NET || s.net_err) {
      return fail_run(&s, th, started, a, RAR_RUN_NET, "下载压缩包网络中断",
                      s.net_err_str[0] ? s.net_err_str : ae, err, errcap);
    }
    return fail_run(&s, th, started, a, RAR_RUN_FORMAT, "无法读取 RAR 压缩流", ae,
                    err, errcap);
  }

  for(;;) {
    rc = archive_read_next_header(a, &entry);
    if(rc == ARCHIVE_EOF) {
      if(extract_all) {
        if(!target_done) {
          return fail_run(&s, th, started, a, RAR_RUN_FORMAT,
                          "压缩包内没有解出目标 .pkg/.fpkg", NULL, err, errcap);
        }
        net_stop_join(&s, th, started);
        src_release(&s, a);
        boot_trace("下载完成后安装·边下载边解压（RAR）: 共解出 %d 个文件，"
                   "最大 pkg %s（%lld 字节，网络共拉取 %lld/%lld 字节），"
                   "原 RAR 压缩包不落盘",
                   extracted, s.req.pkg_rel ? s.req.pkg_rel : target_name,
                   s.req.pkg_size,
                   req->net_done ? __atomic_load_n(req->net_done,
                                                  __ATOMIC_RELAXED) : 0LL,
                   req->rar_total);
        if(err && errcap) {
          err[0] = 0;
        }
        return RAR_RUN_OK;
      }
      return fail_run(&s, th, started, a, RAR_RUN_FORMAT,
                      "压缩包内没有找到可解压的 .pkg/.fpkg", NULL, err, errcap);
    }
    if(rc != ARCHIVE_OK) {
      const char *ae = archive_error_string(a);
      int ab = err_or_cancel(&s);

      if(ab == RAR_RUN_CANCELED) {
        return fail_run(&s, th, started, a, RAR_RUN_CANCELED, "已取消", NULL, err,
                        errcap);
      }
      if(ab == RAR_RUN_PAUSED) {
        return fail_run(&s, th, started, a, RAR_RUN_PAUSED,
                        "已暂停（压缩包流式解压不支持断点，继续将重新下载）", NULL,
                        err, errcap);
      }
      if(ab == RAR_RUN_NET) {
        return fail_run(&s, th, started, a, RAR_RUN_NET, "下载压缩包网络中断",
                        s.net_err_str[0] ? s.net_err_str : ae, err, errcap);
      }
      return fail_run(&s, th, started, a, RAR_RUN_FORMAT, "读取 RAR 头失败", ae,
                      err, errcap);
    }

    {
      const char *pname = archive_entry_pathname_utf8(entry);
      size_t plen;
      int ft = archive_entry_filetype(entry);
      int is_dir_entry = (ft == AE_IFDIR ||
                          (archive_entry_mode(entry) & S_IFMT) == S_IFDIR);

      if(!pname || !pname[0]) {
        pname = archive_entry_pathname(entry);
      }
      if(!pname || !pname[0]) {
        continue;
      }
      plen = strlen(pname);
      if(is_dir_entry) {
        if(extract_all) {
          char drel[384];

          if(sanitize_rel_path((const unsigned char *)pname, plen, drel,
                               sizeof(drel), NULL) == 0) {
            (void)ensure_dir_path(req->out_dir, drel);
          }
        }
        continue;
      }

      if(extract_all) {
        char rel[384];
        int rdir = 0;
        int is_target = 0;

        if(sanitize_rel_path((const unsigned char *)pname, plen, rel,
                             sizeof(rel), &rdir) != 0 || rdir) {
          (void)archive_read_data_skip(a);
          continue;
        }
        if(req->pkg_rel && strcmp(rel, req->pkg_rel) == 0) {
          if((long long)archive_entry_size(entry) != req->pkg_size) {
            (void)archive_read_data_skip(a);
            continue;
          }
          is_target = 1;
        }
        if(is_target && target_done) {
          (void)archive_read_data_skip(a);
          continue;
        }
        if(is_target) {
          long long pkg_size = (long long)archive_entry_size(entry);
          char final_path[1200];
          char tmp_path[1200];
          char why[160];
          char dtail[220];

          if(!is_pkg_bytes(req->pkg_name ? req->pkg_name : "",
                           req->pkg_name ? strlen(req->pkg_name) : 0)) {
            return fail_run(&s, th, started, a, RAR_RUN_FORMAT,
                            "包内文件名异常", NULL, err, errcap);
          }
          if(archive_entry_is_encrypted(entry) ||
             archive_entry_is_data_encrypted(entry)) {
            return fail_run(&s, th, started, a, RAR_RUN_FORMAT,
                            "包内安装包数据已加密，不支持", NULL, err, errcap);
          }
          if(pkg_size <= 0) {
            return fail_run(&s, th, started, a, RAR_RUN_FORMAT,
                            "包内安装包大小无效", NULL, err, errcap);
          }
          if(ensure_parent_dirs(req->out_dir, rel) != 0 ||
             join_out_path(req->out_dir, rel, final_path,
                           sizeof(final_path)) != 0 ||
             make_target_tmp_path(final_path, req->task_id, tmp_path,
                                  sizeof(tmp_path)) != 0) {
            return fail_run(&s, th, started, a, RAR_RUN_IO,
                            "创建解压目录失败", strerror(errno), err, errcap);
          }
          snprintf(s.req_name, sizeof(s.req_name), "%s",
                   target_name[0] ? target_name : rel);
          snprintf(s.final_path, sizeof(s.final_path), "%s", final_path);
          snprintf(s.tmp_path, sizeof(s.tmp_path), "%s", tmp_path);
          boot_trace("下载完成后安装·边下载边解压（RAR）: 顺序解压并落盘全部文件，"
                     "目标 pkg %s（%lld 字节，m%d）", rel, pkg_size,
                     req->method);
          rc = la_extract_entry(&s, a, entry, final_path, tmp_path, pkg_size,
                                req->has_crc ? 1 : 0, req->expected_crc, 1,
                                why, sizeof(why), dtail, sizeof(dtail));
          if(rc == RAR_RUN_BEGIN) {
            net_stop_join(&s, th, started);
            src_release(&s, a);
            if(err && errcap) {
              snprintf(err, errcap, "%s",
                       why[0] ? why : "边下边装启动失败");
            }
            return RAR_RUN_BEGIN;
          }
          if(rc != RAR_RUN_OK) {
            return fail_run(&s, th, started, a, rc, why, dtail, err, errcap);
          }
          target_done = 1;
          extracted++;
          continue;
        }
        /* 非目标条目：一并解压到相对目录；单个损坏/不支持只跳过不阻断 */
        if((ft != 0 && ft != AE_IFREG) ||
           archive_entry_is_encrypted(entry) ||
           archive_entry_is_data_encrypted(entry)) {
          (void)archive_read_data_skip(a);
          continue;
        }
        {
          long long esize = (long long)archive_entry_size(entry);
          char final_path[1200];
          char why[160];
          char dtail[220];

          if(esize < 0 ||
             ensure_parent_dirs(req->out_dir, rel) != 0 ||
             join_out_path(req->out_dir, rel, final_path,
                           sizeof(final_path)) != 0) {
            boot_trace("RAR 边下边解压跳过无法写入的条目 %s", rel);
            (void)archive_read_data_skip(a);
            continue;
          }
          why[0] = 0;
          dtail[0] = 0;
          rc = la_extract_entry(&s, a, entry, final_path, NULL, esize, 0, 0, 0,
                                why, sizeof(why), dtail, sizeof(dtail));
          if(rc == RAR_RUN_OK) {
            extracted++;
            continue;
          }
          if(rc == RAR_RUN_PAUSED || rc == RAR_RUN_CANCELED ||
             rc == RAR_RUN_NET) {
            return fail_run(&s, th, started, a, rc,
                            why[0] ? why : "下载压缩包网络中断", dtail, err,
                            errcap);
          }
          boot_trace("RAR 边下边解压跳过条目 %s：%s", rel,
                     dtail[0] ? dtail : (why[0] ? why : "解压失败"));
          continue;
        }
      }

      /* 单目标模式（边下边装：单个压缩包 / 仅解出目标 pkg） */
      {
        char clean_name[256];
        int match;

        clean_basename(pname, plen, clean_name, sizeof(clean_name));
        match = is_pkg_bytes(pname, plen) &&
                is_pkg_bytes(clean_name, strlen(clean_name)) &&
                (!target_name[0] || strcmp(clean_name, target_name) == 0);
        if(!match) {
          if(archive_read_data_skip(a) != ARCHIVE_OK && !s.net_err) {
            /* 非固实文件跳过失败多为损坏；继续让下一轮或目标检查处理 */
          }
          if(s.net_err || ring_wait_aborted(&s)) {
            int ab = err_or_cancel(&s);

            return fail_run(&s, th, started, a,
                            ab == RAR_RUN_PAUSED ? RAR_RUN_PAUSED :
                            ab == RAR_RUN_CANCELED ? RAR_RUN_CANCELED : RAR_RUN_NET,
                            ab == RAR_RUN_PAUSED ?
                              "已暂停（压缩包流式解压不支持断点，继续将重新下载）" :
                            ab == RAR_RUN_CANCELED ? "已取消" :
                              "下载压缩包网络中断",
                            s.net_err_str, err, errcap);
          }
          continue;
        }
        snprintf(s.req_name, sizeof(s.req_name), "%s", clean_name);
      }

      /* 命中目标 pkg / fpkg */
      {
        long long pkg_size = (long long)archive_entry_size(entry);
        char why[160];
        char dtail[220];

        if(!is_pkg_bytes(s.req_name, strlen(s.req_name))) {
          return fail_run(&s, th, started, a, RAR_RUN_FORMAT, "包内文件名异常",
                          NULL, err, errcap);
        }
        snprintf(s.final_path, sizeof(s.final_path), "%s/%s", req->out_dir,
                 s.req_name);
        snprintf(s.tmp_path, sizeof(s.tmp_path), "%s/.pandl-rarpkg-%d.part",
                 req->out_dir, req->task_id);
        if(archive_entry_is_encrypted(entry) ||
           archive_entry_is_data_encrypted(entry)) {
          return fail_run(&s, th, started, a, RAR_RUN_FORMAT,
                          "包内安装包数据已加密，不支持", NULL, err, errcap);
        }
        if(pkg_size <= 0) {
          return fail_run(&s, th, started, a, RAR_RUN_FORMAT,
                          "包内安装包大小无效", NULL, err, errcap);
        }
        boot_trace("%s（单个压缩包）: 顺序解压 %s → %s（pkg %lld 字节，"
                   "压缩方法 m%d，RAR 共 %lld 字节不落盘）",
                   extract_only ? "下载完成后安装·边下载边解压" :
                                  "边下边装",
                   s.req_name, s.tmp_path, pkg_size, req->method,
                   req->rar_total);
        why[0] = 0;
        dtail[0] = 0;
        rc = la_extract_entry(&s, a, entry, s.final_path, s.tmp_path, pkg_size,
                              req->has_crc ? 1 : 0, req->expected_crc, 1, why,
                              sizeof(why), dtail, sizeof(dtail));
        if(rc == RAR_RUN_BEGIN) {
          net_stop_join(&s, th, started);
          src_release(&s, a);
          if(err && errcap) {
            snprintf(err, errcap, "%s", why[0] ? why : "边下边装启动失败");
          }
          return RAR_RUN_BEGIN;
        }
        if(rc != RAR_RUN_OK) {
          return fail_run(&s, th, started, a, rc, why, dtail, err, errcap);
        }
        if(!extract_only) {
          s.inst.done(req->task_id);
        }
        s.began = 0;
        net_stop_join(&s, th, started);
        src_release(&s, a);
        boot_trace("%s（单个压缩包）: %s 已完整解压 %lld 字节（网络共拉取 "
                   "%lld/%lld 字节），原 RAR 压缩包不落盘",
                   extract_only ? "下载完成后安装·边下载边解压" : "边下边装",
                   s.final_path, pkg_size,
                   req->net_done ? __atomic_load_n(req->net_done,
                                                  __ATOMIC_RELAXED) : 0LL,
                   req->rar_total);
        if(err && errcap) {
          err[0] = 0;
        }
        return RAR_RUN_OK;
      }
    }
  }
}

/* ------------------------------------------------ ZIP Deflate Path B -- */

#define ZIP_IN_CHUNK (64u * 1024u)

/* 从环形缓冲精确跳过 n 字节（丢弃段间 ZIP 局部头/未解压数据）。返回
 * RAR_RUN_OK / PAUSED / CANCELED / NET / FORMAT；*skipped 填已跳字节数。 */
static int
zip_ring_skip(rar_src *s, long long n, unsigned char *tmp, size_t tmpsz,
              long long *skipped) {
  long long done = 0;

  if(skipped) {
    *skipped = 0;
  }
  while(done < n) {
    long long left = n - done;
    size_t want = left < (long long)tmpsz ? (size_t)left : tmpsz;
    int nr = ring_read_chunk(s, tmp, want);
    int ab;

    if(nr < 0) {
      ab = err_or_cancel(s);
      if(skipped) {
        *skipped = done;
      }
      return ab ? ab : RAR_RUN_NET;
    }
    if(nr == 0) {
      if(skipped) {
        *skipped = done;
      }
      return s->net_err ? RAR_RUN_NET : RAR_RUN_FORMAT;
    }
    done += (long long)nr;
  }
  if(skipped) {
    *skipped = done;
  }
  return RAR_RUN_OK;
}

/* 从环形缓冲按 ZIP 条目压缩数据（method 0 存储 / 8 Deflate）解压写入 out_fd，
 * 校验解压字节数与 CRC32（strict_crc 时）。*consumed 返回实际从环形缓冲取走的
 * 字节数（失败后调用方按它对齐下一条目）。 */
static int
zip_ring_extract_entry(rar_src *s, int out_fd, long long pack_bytes,
                       long long file_size, int method, int strict_crc,
                       uint32_t expected_crc, int do_mark, int task_id,
                       unsigned char *in_buf, unsigned char *dict,
                       tinfl_decompressor *dec, long long *consumed,
                       char *why, size_t whycap, char *detail,
                       size_t detailcap) {
  long long pos = 0;
  long long in_total = 0;
  uint32_t tab[256];
  uint32_t run_crc = 0;
  int ret = RAR_RUN_OK;

  if(why && whycap) {
    why[0] = 0;
  }
  if(detail && detailcap) {
    detail[0] = 0;
  }
  if(consumed) {
    *consumed = 0;
  }
  if(pack_bytes < 0 || file_size < 0) {
    snprintf(why, whycap, "ZIP 条目大小异常");
    return RAR_RUN_FORMAT;
  }
  crc32_table(tab);
  if(method == 0) {
    if(pack_bytes != file_size) {
      snprintf(why, whycap, "ZIP 存储条目压缩大小与解压大小不一致");
      return RAR_RUN_FORMAT;
    }
    while(pos < file_size) {
      long long left = file_size - pos;
      size_t want = left < (long long)ZIP_IN_CHUNK ? (size_t)left : ZIP_IN_CHUNK;
      int nr = ring_read_chunk(s, in_buf, want);
      int ab;

      if(nr < 0) {
        ab = err_or_cancel(s);
        snprintf(why, whycap, ab == RAR_RUN_PAUSED ?
                   "已暂停（压缩流不支持断点，继续将重新下载）" :
                   ab == RAR_RUN_CANCELED ? "已取消" :
                                          "下载压缩包网络中断");
        if(ab == 0) {
          ab = RAR_RUN_NET;
        }
        ret = ab;
        goto out;
      }
      if(nr == 0) {
        if(s->net_err) {
          snprintf(why, whycap, "下载压缩包网络中断");
          snprintf(detail, detailcap, "%s", s->net_err_str);
          ret = RAR_RUN_NET;
        } else {
          snprintf(why, whycap, "ZIP 存储数据提前结束（数据不完整）");
          ret = RAR_RUN_FORMAT;
        }
        goto out;
      }
      if(pwrite_all(out_fd, in_buf, (size_t)nr, pos) != 0) {
        snprintf(why, whycap, "写入解压文件失败");
        snprintf(detail, detailcap, "%s", strerror(errno));
        ret = RAR_RUN_IO;
        goto out;
      }
      in_total += (long long)nr;
      run_crc = crc32_upd(tab, run_crc, in_buf, (size_t)nr);
      if(do_mark) {
        s->inst.mark(task_id, pos, pos + (long long)nr);
      }
      pos += (long long)nr;
    }
  } else if(method == 8) {
    size_t in_off = 0;
    size_t in_len = 0;
    size_t dict_ofs = 0;

    tinfl_init(dec);
    for(;;) {
      size_t avail_in;
      size_t in_used;
      size_t out_sz;
      mz_uint32 flags;
      tinfl_status st;

      if(in_off == in_len) {
        long long left;
        size_t want;
        int nr;
        int ab = err_or_cancel(s);

        if(ab != 0) {
          snprintf(why, whycap, ab == RAR_RUN_PAUSED ?
                     "已暂停（压缩流不支持断点，继续将重新下载）" :
                     ab == RAR_RUN_CANCELED ? "已取消" : "下载压缩包网络中断");
          ret = ab;
          goto out;
        }
        if(in_total >= pack_bytes) {
          snprintf(why, whycap, "ZIP 压缩流提前结束（数据不完整）");
          ret = RAR_RUN_FORMAT;
          goto out;
        }
        left = pack_bytes - in_total;
        want = left < (long long)ZIP_IN_CHUNK ? (size_t)left : ZIP_IN_CHUNK;
        nr = ring_read_chunk(s, in_buf, want);
        if(nr < 0) {
          ab = err_or_cancel(s);
          if(ab == 0) {
            ab = RAR_RUN_NET;
          }
          snprintf(why, whycap, ab == RAR_RUN_PAUSED ?
                     "已暂停（压缩流不支持断点，继续将重新下载）" :
                     ab == RAR_RUN_CANCELED ? "已取消" : "下载压缩包网络中断");
          ret = ab;
          goto out;
        }
        if(nr == 0) {
          if(s->net_err) {
            snprintf(why, whycap, "下载压缩包网络中断");
            snprintf(detail, detailcap, "%s", s->net_err_str);
            ret = RAR_RUN_NET;
          } else {
            snprintf(why, whycap, "压缩包网络流提前中断");
            ret = RAR_RUN_NET;
          }
          goto out;
        }
        in_off = 0;
        in_len = (size_t)nr;
        in_total += (long long)nr;
      }
      avail_in = in_len - in_off;
      in_used = avail_in;
      out_sz = TINFL_LZ_DICT_SIZE - dict_ofs;
      flags = (in_total < pack_bytes) ? TINFL_FLAG_HAS_MORE_INPUT : 0u;
      st = tinfl_decompress(dec, in_buf + in_off, &in_used, dict,
                            dict + dict_ofs, &out_sz, flags);
      in_off += in_used;
      if(out_sz > 0) {
        if((long long)out_sz > file_size - pos) {
          snprintf(why, whycap, "解压字节超出声明大小");
          ret = RAR_RUN_FORMAT;
          goto out;
        }
        if(pwrite_all(out_fd, dict + dict_ofs, out_sz, pos) != 0) {
          snprintf(why, whycap, "写入解压文件失败");
          snprintf(detail, detailcap, "%s", strerror(errno));
          ret = RAR_RUN_IO;
          goto out;
        }
        run_crc = crc32_upd(tab, run_crc, dict + dict_ofs, out_sz);
        if(do_mark) {
          s->inst.mark(task_id, pos, pos + (long long)out_sz);
        }
        pos += (long long)out_sz;
        dict_ofs = (dict_ofs + out_sz) & (TINFL_LZ_DICT_SIZE - 1);
      }
      if(st == TINFL_STATUS_DONE) {
        break;
      }
      if(st != TINFL_STATUS_HAS_MORE_OUTPUT &&
         st != TINFL_STATUS_NEEDS_MORE_INPUT) {
        snprintf(why, whycap, "ZIP 解压失败（包可能损坏）");
        snprintf(detail, detailcap, "inflate 状态码 %d", (int)st);
        ret = RAR_RUN_FORMAT;
        goto out;
      }
      if(in_used == 0 && out_sz == 0) {
        snprintf(why, whycap, "ZIP 解压无进展（数据异常）");
        ret = RAR_RUN_FORMAT;
        goto out;
      }
    }
  } else {
    snprintf(why, whycap, "ZIP 压缩方式 m%d 不支持", method);
    ret = RAR_RUN_FORMAT;
    goto out;
  }

  if(pos != file_size) {
    snprintf(why, whycap, "解压字节数与声明不符");
    snprintf(detail, detailcap, "实解 %lld 字节，应为 %lld 字节", pos,
             file_size);
    ret = RAR_RUN_FORMAT;
    goto out;
  }
  if(strict_crc && run_crc != expected_crc) {
    snprintf(why, whycap, "内嵌安装包数据 CRC32 校验失败（包可能损坏）");
    snprintf(detail, detailcap, "CRC32 不符（实算 %08x，目录记录 %08x）",
             run_crc, expected_crc);
    ret = RAR_RUN_FORMAT;
    goto out;
  }

out:
  if(consumed) {
    *consumed = in_total;
  }
  return ret;
}

int
zip_stream_run(const rar_stream_req *req, char *err, size_t errcap) {
  rar_src s;
  pthread_t th;
  int started = 0;
  rar_inst_hooks def_inst;
  unsigned char *in_buf = NULL;
  unsigned char *dict = NULL;
  tinfl_decompressor *dec = NULL;
  uint32_t tab[256];
  uint32_t run_crc = 0;
  size_t in_off = 0;
  size_t in_len = 0;
  long long in_total = 0;
  long long pkg_size = 0;
  long long pos = 0;
  size_t dict_ofs = 0;
  int extract_only = 0;
  int extract_all = 0;
  char detail[256];

  if(err && errcap) {
    err[0] = 0;
  }
  detail[0] = 0;
  memset(&s, 0, sizeof(s));
  pthread_mutex_init(&s.lock, NULL);
  pthread_cond_init(&s.cond, NULL);
  s.fd = -1;
  s.seg_fd = -1;
  def_inst.begin = io_begin;
  def_inst.mark = io_mark;
  def_inst.done = io_done;
  def_inst.abort = io_abort;

  if(!req || !req->url || !req->out_dir || !req->out_dir[0] ||
     req->task_id <= 0 || req->start_off < 0 || req->pack_bytes <= 0 ||
     req->pkg_size <= 0 || !req->pkg_name || !req->pkg_name[0]) {
    if(err && errcap) {
      snprintf(err, errcap, "ZIP 流式参数无效");
    }
    return RAR_RUN_FORMAT;
  }
  s.req = *req;
  s.pub = *req;
  extract_only = req->extract_only ? 1 : 0;
  extract_all = (extract_only && req->extract_all) ? 1 : 0;
  s.http_fn = g_test_http ? g_test_http : http_perform;
  s.inst = g_test_inst_set ? g_test_inst : def_inst;
  pkg_size = req->pkg_size;

  clean_basename(req->pkg_name, strlen(req->pkg_name), s.req_name,
                 sizeof(s.req_name));
  if(!is_pkg_bytes(s.req_name, strlen(s.req_name))) {
    if(err && errcap) {
      snprintf(err, errcap, "ZIP 包内文件名异常");
    }
    src_release(&s, NULL);
    return RAR_RUN_FORMAT;
  }
  s.req.pkg_name = s.req_name;
  s.req.rar_total = req->rar_total;
  if(extract_all) {
    long long max_end = 0;
    int found_target = 0;
    int zi;

    if(!req->zip_entries || req->zip_entry_count <= 0 || !req->pkg_rel ||
       !req->pkg_rel[0]) {
      if(err && errcap) {
        snprintf(err, errcap, "ZIP 全量解压缺少条目表或目标相对路径");
      }
      src_release(&s, NULL);
      return RAR_RUN_FORMAT;
    }
    for(zi = 0; zi < req->zip_entry_count; zi++) {
      const zip_arc_entry *e = &req->zip_entries[zi];

      if(e->is_dir) {
        continue;
      }
      if(strcmp(e->rel, req->pkg_rel) == 0) {
        found_target = 1;
        if(e->encrypted || e->unsupported ||
           (e->method != 0 && e->method != 8) || e->file_size != pkg_size ||
           e->data_off < 0 || e->pack_size < 0) {
          if(err && errcap) {
            snprintf(err, errcap, "ZIP 目标 pkg 条目信息与预检不符");
          }
          src_release(&s, NULL);
          return RAR_RUN_FORMAT;
        }
      }
      if(e->encrypted || e->unsupported ||
         (e->method != 0 && e->method != 8) || e->data_off < 0 ||
         e->pack_size < 0) {
        continue;
      }
      if(e->data_off + e->pack_size > max_end) {
        max_end = e->data_off + e->pack_size;
      }
    }
    if(!found_target || max_end <= 0) {
      if(err && errcap) {
        snprintf(err, errcap, "ZIP 全量解压条目表中没有可用目标 pkg");
      }
      src_release(&s, NULL);
      return RAR_RUN_FORMAT;
    }
    /* 全量解压必须从 ZIP 文件头顺序拉到最后一个可解条目的末尾 */
    s.pub.start_off = 0;
    s.pub.pack_bytes = max_end;
    s.pub.net_fetch_off = 0;
    s.pub.net_fetch_bytes = max_end;
  }

  s.cap = RAR_RING_BYTES;
  s.buf = (unsigned char *)malloc(s.cap);
  s.bounce = (unsigned char *)malloc(RAR_BOUNCE_BYTES);
  in_buf = (unsigned char *)malloc(ZIP_IN_CHUNK);
  dict = (unsigned char *)malloc(TINFL_LZ_DICT_SIZE);
  dec = tinfl_decompressor_alloc();
  if(!s.buf || !s.bounce || !in_buf || !dict || !dec) {
    free(in_buf);
    free(dict);
    if(dec) {
      tinfl_decompressor_free(dec);
    }
    src_release(&s, NULL);
    if(err && errcap) {
      snprintf(err, errcap, "内存不足（ZIP 流式缓冲）");
    }
    return RAR_RUN_IO;
  }
  if(req->net_done) {
    __atomic_store_n(req->net_done, 0LL, __ATOMIC_RELAXED);
  }

#define ZIP_FAIL(rc_code, why, det)                                           \
  do {                                                                        \
    free(in_buf);                                                             \
    free(dict);                                                               \
    tinfl_decompressor_free(dec);                                             \
    return fail_run(&s, th, started, NULL, (rc_code), (why), (det), err,      \
                    errcap);                                                  \
  } while(0)

#define ZIP_ABORT_CHECK()                                                     \
  do {                                                                        \
    int ab_ = err_or_cancel(&s);                                              \
    if(ab_ == RAR_RUN_PAUSED) {                                               \
      ZIP_FAIL(RAR_RUN_PAUSED,                                                \
               "已暂停（压缩流不支持断点，继续将重新下载）", NULL);            \
    }                                                                         \
    if(ab_ == RAR_RUN_CANCELED) {                                             \
      ZIP_FAIL(RAR_RUN_CANCELED, "已取消", NULL);                              \
    }                                                                         \
  } while(0)

  if(pthread_create(&th, NULL, net_thread_main, &s) != 0) {
    free(in_buf);
    free(dict);
    tinfl_decompressor_free(dec);
    src_release(&s, NULL);
    if(err && errcap) {
      snprintf(err, errcap, "无法创建 ZIP 网络下载线程");
    }
    return RAR_RUN_NET;
  }
  started = 1;

  if(extract_all) {
    const zip_arc_entry *zents = req->zip_entries;
    long long cur = 0;
    int target_done = 0;
    int extracted = 0;
    int zi;
    char why[180];
    char dtail[220];

    crc32_table(tab);
    boot_trace("下载完成后安装·边下载边解压（ZIP）: 顺序解压全部 %d 个条目，"
               "目标 pkg %s（%lld 字节）",
               req->zip_entry_count, req->pkg_rel, pkg_size);
    for(zi = 0; zi < req->zip_entry_count; zi++) {
      const zip_arc_entry *ent = &zents[zi];
      int is_target;
      char final_path[1200];
      char tmp_path[1200];
      int out_fd = -1;
      long long consumed = 0;
      long long skipped = 0;
      int erc;

      if(!ent->rel[0]) {
        continue;
      }
      if(ent->is_dir) {
        (void)ensure_dir_path(req->out_dir, ent->rel);
        continue;
      }
      if(ent->data_off < cur) {
        ZIP_FAIL(RAR_RUN_FORMAT, "ZIP 条目数据区间重叠", ent->rel);
      }
      if(ent->data_off > cur) {
        erc = zip_ring_skip(&s, ent->data_off - cur, in_buf, ZIP_IN_CHUNK,
                            &skipped);
        if(erc != RAR_RUN_OK) {
          ZIP_FAIL(erc, erc == RAR_RUN_PAUSED ?
                     "已暂停（压缩流不支持断点，继续将重新下载）" :
                   erc == RAR_RUN_CANCELED ? "已取消" :
                                             "下载压缩包网络中断",
                   s.net_err_str);
        }
        cur = ent->data_off;
      }
      is_target = (strcmp(ent->rel, req->pkg_rel) == 0);
      if(ent->encrypted || ent->unsupported ||
         (ent->method != 0 && ent->method != 8) ||
         ent->pack_size < 0 || ent->file_size < 0) {
        if(is_target) {
          ZIP_FAIL(RAR_RUN_FORMAT, "ZIP 目标 pkg 条目不可解压", ent->rel);
        }
        boot_trace("ZIP 边下边解压跳过不支持/加密条目 %s（m%d）", ent->rel,
                   ent->method);
        continue;
      }
      if(is_target && target_done) {
        continue;
      }
      if(ensure_parent_dirs(req->out_dir, ent->rel) != 0 ||
         join_out_path(req->out_dir, ent->rel, final_path,
                       sizeof(final_path)) != 0) {
        if(is_target) {
          ZIP_FAIL(RAR_RUN_IO, "创建解压目录失败", strerror(errno));
        }
        boot_trace("ZIP 边下边解压跳过无法建目录的条目 %s", ent->rel);
        continue;
      }
      tmp_path[0] = 0;
      if(is_target) {
        if(make_target_tmp_path(final_path, req->task_id, tmp_path,
                                sizeof(tmp_path)) != 0) {
          ZIP_FAIL(RAR_RUN_IO, "解压临时路径过长", NULL);
        }
        unlink(tmp_path);
        snprintf(s.final_path, sizeof(s.final_path), "%s", final_path);
        snprintf(s.tmp_path, sizeof(s.tmp_path), "%s", tmp_path);
        out_fd = open(tmp_path, O_RDWR | O_CREAT | O_TRUNC | O_BINARY, 0777);
      } else {
        out_fd = open(final_path, O_RDWR | O_CREAT | O_TRUNC | O_BINARY, 0777);
      }
      if(out_fd < 0 || fchmod(out_fd, 0777) != 0 ||
         (ent->file_size > 0 &&
          ftruncate(out_fd, (off_t)ent->file_size) != 0)) {
        if(out_fd >= 0) {
          close(out_fd);
        }
        if(tmp_path[0]) {
          unlink(tmp_path);
        } else {
          unlink(final_path);
        }
        if(is_target) {
          ZIP_FAIL(RAR_RUN_IO, "创建解压文件失败", strerror(errno));
        }
        boot_trace("ZIP 边下边解压跳过无法写入的条目 %s：%s", ent->rel,
                   strerror(errno));
        continue;
      }
      s.fd = out_fd;
      why[0] = 0;
      dtail[0] = 0;
      erc = zip_ring_extract_entry(&s, out_fd, ent->pack_size, ent->file_size,
                                   ent->method,
                                   is_target ? (req->has_crc ? 1 : 0) :
                                               (ent->has_crc ? 1 : 0),
                                   is_target ? req->expected_crc : ent->crc32,
                                   0, req->task_id, in_buf, dict, dec,
                                   &consumed, why, sizeof(why), dtail,
                                   sizeof(dtail));
      cur = ent->data_off + consumed;
      if(erc != RAR_RUN_OK) {
        close(out_fd);
        s.fd = -1;
        if(tmp_path[0]) {
          unlink(tmp_path);
        } else {
          unlink(final_path);
        }
        if(erc == RAR_RUN_PAUSED || erc == RAR_RUN_CANCELED ||
           erc == RAR_RUN_NET || is_target) {
          ZIP_FAIL(erc, why[0] ? why : "ZIP 解压失败",
                   dtail[0] ? dtail : NULL);
        }
        boot_trace("ZIP 边下边解压跳过失败条目 %s：%s", ent->rel,
                   dtail[0] ? dtail : why);
        continue;
      }
      if(is_target) {
        if(fsync(out_fd) != 0) {
          close(out_fd);
          s.fd = -1;
          unlink(tmp_path);
          ZIP_FAIL(RAR_RUN_IO, "解压文件落盘失败", strerror(errno));
        }
        close(out_fd);
        s.fd = -1;
        unlink(final_path);
        if(rename(tmp_path, final_path) != 0) {
          unlink(tmp_path);
          s.tmp_path[0] = 0;
          ZIP_FAIL(RAR_RUN_IO, "解压文件改名失败", strerror(errno));
        }
        s.tmp_path[0] = 0;
        target_done = 1;
        extracted++;
      } else {
        close(out_fd);
        s.fd = -1;
        extracted++;
      }
    }
    if(!target_done) {
      ZIP_FAIL(RAR_RUN_FORMAT, "ZIP 压缩包内未解出目标 pkg 条目", NULL);
    }
    net_stop_join(&s, th, started);
    src_release(&s, NULL);
    free(in_buf);
    free(dict);
    tinfl_decompressor_free(dec);
    boot_trace("下载完成后安装·边下载边解压（ZIP）: 共解出 %d 个文件，目标 "
               "pkg %s（%lld 字节，网络拉取压缩数据 %lld/%lld 字节），"
               "原 ZIP 不落盘",
               extracted, req->pkg_rel, pkg_size,
               req->net_done ? __atomic_load_n(req->net_done,
                                              __ATOMIC_RELAXED) : 0LL,
               req->rar_total);
    if(err && errcap) {
      err[0] = 0;
    }
    return RAR_RUN_OK;
  }

  snprintf(s.final_path, sizeof(s.final_path), "%s/%s", req->out_dir, s.req_name);
  snprintf(s.tmp_path, sizeof(s.tmp_path), "%s/.pandl-rarpkg-%d.part",
           req->out_dir, req->task_id);

  s.fd = open(s.tmp_path, O_RDWR | O_CREAT | O_TRUNC | O_BINARY, 0777);
  if(s.fd < 0 || fchmod(s.fd, 0777) != 0 ||
     ftruncate(s.fd, (off_t)pkg_size) != 0) {
    int se = errno;

    snprintf(detail, sizeof(detail), "%s (%d)", strerror(se), se);
    ZIP_FAIL(RAR_RUN_IO, "预分配临时安装包失败", detail);
  }
  if(!extract_only) {
    s.began = s.inst.begin(req->task_id, s.tmp_path, s.req_name, pkg_size, err,
                           errcap) == 0;
    if(!s.began) {
      snprintf(detail, sizeof(detail), "%s",
               (err && err[0]) ? err : "边下边装启动失败");
      net_stop_join(&s, th, started);
      close(s.fd);
      s.fd = -1;
      unlink(s.tmp_path);
      free(in_buf);
      free(dict);
      tinfl_decompressor_free(dec);
      src_release(&s, NULL);
      if(err && errcap) {
        snprintf(err, errcap, "%s", detail);
      }
      return RAR_RUN_BEGIN;
    }
  }

  boot_trace("%s（单个压缩包）: ZIP 顺序解压 %s（pkg %lld 字节，压缩数据 "
             "%lld 字节 @%lld，ZIP 共 %lld 字节不落盘）",
             extract_only ? "下载完成后安装·边下载边解压" : "边下边装",
             s.req_name, pkg_size, req->pack_bytes, req->start_off,
             req->rar_total);

  crc32_table(tab);
  if(req->method == 0) {
    /* 存储模式：压缩区字节即 pkg 原字节，直接顺序拷贝（同样边下边写盘）。 */
    if(req->pack_bytes != pkg_size) {
      ZIP_FAIL(RAR_RUN_FORMAT, "ZIP 存储条目压缩大小与解压大小不一致", NULL);
    }
    while(pos < pkg_size) {
      long long left;
      size_t want;
      int nr;

      ZIP_ABORT_CHECK();
      left = pkg_size - pos;
      want = left < (long long)ZIP_IN_CHUNK ? (size_t)left : ZIP_IN_CHUNK;
      nr = ring_read_chunk(&s, in_buf, want);
      if(nr < 0) {
        ZIP_ABORT_CHECK();
        if(s.net_err) {
          ZIP_FAIL(RAR_RUN_NET, "下载压缩包网络中断",
                   s.net_err_str[0] ? s.net_err_str : NULL);
        }
        ZIP_FAIL(RAR_RUN_NET, "下载压缩包网络中断", NULL);
      }
      if(nr == 0) {
        if(s.net_err) {
          ZIP_FAIL(RAR_RUN_NET, "下载压缩包网络中断",
                   s.net_err_str[0] ? s.net_err_str : NULL);
        }
        ZIP_FAIL(RAR_RUN_FORMAT, "ZIP 存储数据提前结束（数据不完整）", NULL);
      }
      if(pwrite_all(s.fd, in_buf, (size_t)nr, pos) != 0) {
        snprintf(detail, sizeof(detail), "写入临时安装包失败: %s",
                 strerror(errno));
        ZIP_FAIL(RAR_RUN_IO, detail, NULL);
      }
      run_crc = crc32_upd(tab, run_crc, in_buf, (size_t)nr);
      if(!extract_only) {
        s.inst.mark(req->task_id, pos, pos + (long long)nr);
      }
      pos += (long long)nr;
    }
  } else {
  for(;;) {
    size_t avail_in;
    size_t in_used;
    size_t out_sz;
    mz_uint32 flags;
    tinfl_status st;

    ZIP_ABORT_CHECK();

    if(in_off == in_len) {
      long long left;
      size_t want;
      int nr;

      if(in_total >= req->pack_bytes) {
        ZIP_FAIL(RAR_RUN_FORMAT, "ZIP 压缩流提前结束（数据不完整）", NULL);
      }
      left = req->pack_bytes - in_total;
      want = left < (long long)ZIP_IN_CHUNK ? (size_t)left : ZIP_IN_CHUNK;
      nr = ring_read_chunk(&s, in_buf, want);
      if(nr < 0) {
        ZIP_ABORT_CHECK();
        if(s.net_err) {
          ZIP_FAIL(RAR_RUN_NET, "下载压缩包网络中断",
                   s.net_err_str[0] ? s.net_err_str : NULL);
        }
        ZIP_FAIL(RAR_RUN_NET, "下载压缩包网络中断", NULL);
      }
      if(nr == 0) {
        if(s.net_err) {
          ZIP_FAIL(RAR_RUN_NET, "下载压缩包网络中断",
                   s.net_err_str[0] ? s.net_err_str : NULL);
        }
        ZIP_FAIL(RAR_RUN_NET, "压缩包网络流提前中断", NULL);
      }
      in_off = 0;
      in_len = (size_t)nr;
      in_total += (long long)nr;
    }

    avail_in = in_len - in_off;
    in_used = avail_in;
    out_sz = TINFL_LZ_DICT_SIZE - dict_ofs;
    /* 所有 pack_bytes 压缩字节都已装入 in_buf 时清空 HAS_MORE_INPUT：
     * 告诉 tinfl 输入 slice 之后确实没有更多字节，截断流才能判 FAILED。 */
    flags = (in_total < req->pack_bytes) ? TINFL_FLAG_HAS_MORE_INPUT : 0u;

    st = tinfl_decompress(dec, in_buf + in_off, &in_used, dict,
                          dict + dict_ofs, &out_sz, flags);
    in_off += in_used;

    if(out_sz > 0) {
      if((long long)out_sz > pkg_size - pos) {
        ZIP_FAIL(RAR_RUN_FORMAT, "解压字节超出声明大小", NULL);
      }
      if(pwrite_all(s.fd, dict + dict_ofs, out_sz, pos) != 0) {
        snprintf(detail, sizeof(detail), "写入临时安装包失败: %s",
                 strerror(errno));
        ZIP_FAIL(RAR_RUN_IO, detail, NULL);
      }
      run_crc = crc32_upd(tab, run_crc, dict + dict_ofs, out_sz);
      if(!extract_only) {
        s.inst.mark(req->task_id, pos, pos + (long long)out_sz);
      }
      pos += (long long)out_sz;
      dict_ofs = (dict_ofs + out_sz) & (TINFL_LZ_DICT_SIZE - 1);
    }

    if(st == TINFL_STATUS_DONE) {
      break;
    }
    if(st != TINFL_STATUS_HAS_MORE_OUTPUT &&
       st != TINFL_STATUS_NEEDS_MORE_INPUT) {
      snprintf(detail, sizeof(detail), "inflate 状态码 %d", (int)st);
      ZIP_FAIL(RAR_RUN_FORMAT, "ZIP 解压失败（包可能损坏）", detail);
    }
    if(in_used == 0 && out_sz == 0) {
      ZIP_FAIL(RAR_RUN_FORMAT, "ZIP 解压无进展（数据异常）", NULL);
    }
  }
  }

  ZIP_ABORT_CHECK();
  if(s.net_err && pos != pkg_size) {
    ZIP_FAIL(RAR_RUN_NET, "下载压缩包网络中断",
             s.net_err_str[0] ? s.net_err_str : NULL);
  }
  if(pos != pkg_size) {
    snprintf(detail, sizeof(detail), "实解 %lld 字节，应为 %lld 字节", pos,
             pkg_size);
    ZIP_FAIL(RAR_RUN_FORMAT, "解压字节数与声明不符", detail);
  }
  if(req->has_crc && run_crc != req->expected_crc) {
    snprintf(detail, sizeof(detail), "CRC32 不符（实算 %08x，目录记录 %08x）",
             run_crc, req->expected_crc);
    ZIP_FAIL(RAR_RUN_FORMAT, "内嵌安装包数据 CRC32 校验失败（包可能损坏）",
             detail);
  }
  if(fsync(s.fd) != 0) {
    snprintf(detail, sizeof(detail), "落盘失败: %s", strerror(errno));
    ZIP_FAIL(RAR_RUN_IO, detail, NULL);
  }

  close(s.fd);
  s.fd = -1;
  unlink(s.final_path);
  if(rename(s.tmp_path, s.final_path) != 0) {
    snprintf(detail, sizeof(detail), "改名为 %s 失败: %s", s.final_path,
             strerror(errno));
    ZIP_FAIL(RAR_RUN_IO, "安装包保存改名失败", detail);
  }
  if(!extract_only) {
    s.inst.done(req->task_id);
  }
  s.began = 0;
  net_stop_join(&s, th, started);
  src_release(&s, NULL);
  free(in_buf);
  free(dict);
  tinfl_decompressor_free(dec);
  boot_trace("%s（单个压缩包）: %s 已完整解压 %lld 字节（网络拉取压缩数据 "
             "%lld/%lld 字节），原 ZIP 不落盘",
             extract_only ? "下载完成后安装·边下载边解压" : "边下边装",
             s.final_path, pkg_size,
             req->net_done ? __atomic_load_n(req->net_done,
                                            __ATOMIC_RELAXED) : 0LL,
             req->pack_bytes);
  if(err && errcap) {
    err[0] = 0;
  }
  return RAR_RUN_OK;

#undef ZIP_FAIL
#undef ZIP_ABORT_CHECK
}

/* -------------------------------------- 本地完整压缩包解压（0.17.3） -- */

typedef struct {
  int fd;
  int err;
} local_rd_ctx;

/* 按绝对偏移从本地 archive fd 精确读 len 字节（成功 0，失败 -1）。 */
static int
local_fd_range_read(void *vctx, long long off, size_t len,
                    unsigned char *dst) {
  local_rd_ctx *c = (local_rd_ctx *)vctx;
  size_t got = 0;

  while(got < len) {
    ssize_t n = fd_pread(c->fd, dst + got, len - got, off + (long long)got);

    if(n < 0) {
      if(errno == EINTR) {
        continue;
      }
      c->err = 1;
      return -1;
    }
    if(n == 0) {
      c->err = 1;
      return -1;
    }
    got += (size_t)n;
  }
  return 0;
}

static int
local_pkg_reject_reason(const rar_pkg_info *info, int is_zip, char *err,
                        size_t errcap) {
  if(!is_zip && info->dict_shift > RAR5_MAX_DICT_SHIFT) {
    snprintf(err, errcap, "RAR5 字典超过解压上限 2048 MiB，无法解压");
    return -1;
  }
  if(info->encrypted) {
    snprintf(err, errcap, "压缩包内 pkg 已加密，无法解压");
    return -1;
  }
  if(info->split) {
    snprintf(err, errcap, "压缩包内 pkg 跨卷分片，无法解压");
    return -1;
  }
  if(info->unsupported || (is_zip && info->method != 0 && info->method != 8)) {
    snprintf(err, errcap,
             "压缩包内 pkg 压缩方式 m%d 或头特性不支持（ZIP 仅存储/Deflate，RAR 需内置支持）",
             info->method);
    return -1;
  }
  if(info->pkg_size <= 0 || info->pack_size <= 0 ||
     !is_pkg_bytes(info->pkg_name, strlen(info->pkg_name)) ||
     strchr(info->pkg_name, '/') || strchr(info->pkg_name, '\\')) {
    snprintf(err, errcap, "压缩包内 pkg 条目信息异常");
    return -1;
  }
  return 0;
}

/* 从本地压缩包 fd 精确解出一个 ZIP 条目并写入 out_fd（按偏移 pwrite），
 * 校验解压字节数与中央目录 CRC32。返回 RAR_RUN_OK / RAR_RUN_FORMAT / RAR_RUN_IO。 */
static int
zip_fd_entry_to_fd(local_rd_ctx *rc, const zip_arc_entry *ent, int out_fd,
                   unsigned char *in_buf, unsigned char *dict,
                   tinfl_decompressor *dec, uint32_t tab[256], char *err,
                   size_t errcap) {
  long long pos = 0;
  uint32_t run_crc = 0;

  if(ent->file_size < 0 || ent->pack_size < 0) {
    snprintf(err, errcap, "ZIP 条目大小异常");
    return RAR_RUN_FORMAT;
  }
  if(ent->method == 0) {
    if(ent->pack_size != ent->file_size) {
      snprintf(err, errcap, "ZIP 存储条目压缩大小与解压大小不一致");
      return RAR_RUN_FORMAT;
    }
    while(pos < ent->file_size) {
      long long left = ent->file_size - pos;
      size_t want = left < (long long)ZIP_IN_CHUNK ? (size_t)left : ZIP_IN_CHUNK;

      if(local_fd_range_read(rc, ent->data_off + pos, want, in_buf) != 0) {
        snprintf(err, errcap, "读取压缩包数据失败: %s", strerror(errno));
        return RAR_RUN_IO;
      }
      if(pwrite_all(out_fd, in_buf, want, pos) != 0) {
        snprintf(err, errcap, "写入解压文件失败: %s", strerror(errno));
        return RAR_RUN_IO;
      }
      run_crc = crc32_upd(tab, run_crc, in_buf, want);
      pos += (long long)want;
    }
  } else if(ent->method == 8) {
    size_t in_off = 0;
    size_t in_len = 0;
    long long in_total = 0;
    size_t dict_ofs = 0;

    tinfl_init(dec);
    for(;;) {
      size_t avail_in;
      size_t in_used;
      size_t out_sz;
      mz_uint32 flags;
      tinfl_status tst;

      if(in_off == in_len) {
        long long left;
        size_t want;

        if(in_total >= ent->pack_size) {
          snprintf(err, errcap, "ZIP 压缩流提前结束（数据不完整）");
          return RAR_RUN_FORMAT;
        }
        left = ent->pack_size - in_total;
        want = left < (long long)ZIP_IN_CHUNK ? (size_t)left : ZIP_IN_CHUNK;
        if(local_fd_range_read(rc, ent->data_off + in_total, want, in_buf) !=
           0) {
          snprintf(err, errcap, "读取压缩包压缩数据失败: %s", strerror(errno));
          return RAR_RUN_IO;
        }
        in_off = 0;
        in_len = want;
        in_total += (long long)want;
      }
      avail_in = in_len - in_off;
      in_used = avail_in;
      out_sz = TINFL_LZ_DICT_SIZE - dict_ofs;
      flags = (in_total < ent->pack_size) ? TINFL_FLAG_HAS_MORE_INPUT : 0u;
      tst = tinfl_decompress(dec, in_buf + in_off, &in_used, dict,
                             dict + dict_ofs, &out_sz, flags);
      in_off += in_used;
      if(out_sz > 0) {
        if((long long)out_sz > ent->file_size - pos) {
          snprintf(err, errcap, "ZIP 解压字节超出声明大小");
          return RAR_RUN_FORMAT;
        }
        if(pwrite_all(out_fd, dict + dict_ofs, out_sz, pos) != 0) {
          snprintf(err, errcap, "写入解压文件失败: %s", strerror(errno));
          return RAR_RUN_IO;
        }
        run_crc = crc32_upd(tab, run_crc, dict + dict_ofs, out_sz);
        pos += (long long)out_sz;
        dict_ofs = (dict_ofs + out_sz) & (TINFL_LZ_DICT_SIZE - 1);
      }
      if(tst == TINFL_STATUS_DONE) {
        break;
      }
      if(tst != TINFL_STATUS_HAS_MORE_OUTPUT &&
         tst != TINFL_STATUS_NEEDS_MORE_INPUT) {
        snprintf(err, errcap, "ZIP 解压失败（包可能损坏，inflate 状态 %d）",
                 (int)tst);
        return RAR_RUN_FORMAT;
      }
      if(in_used == 0 && out_sz == 0) {
        snprintf(err, errcap, "ZIP 解压无进展（数据异常）");
        return RAR_RUN_FORMAT;
      }
    }
  } else {
    snprintf(err, errcap, "ZIP 压缩方式 m%d 不支持", ent->method);
    return RAR_RUN_FORMAT;
  }
  if(pos != ent->file_size) {
    snprintf(err, errcap, "ZIP 解压字节数不符：实解 %lld，应为 %lld", pos,
             ent->file_size);
    return RAR_RUN_FORMAT;
  }
  if(ent->has_crc && run_crc != ent->crc32) {
    snprintf(err, errcap, "ZIP 解压 CRC32 不符（实算 %08x，目录 %08x）",
             run_crc, ent->crc32);
    return RAR_RUN_FORMAT;
  }
  return RAR_RUN_OK;
}

int
zip_extract_local(const char *archive_path, const char *out_dir, int task_id,
                  char *out_name, size_t name_cap, long long *out_size,
                  char *err, size_t errcap) {
  local_rd_ctx rc;
  rar_pkg_info info;
  zip_arc_entry *entries = NULL;
  int entry_count = 0;
  struct stat st;
  int fd = -1;
  char reason[200];
  char aerr[200];
  unsigned char *in_buf = NULL;
  unsigned char *dict = NULL;
  tinfl_decompressor *dec = NULL;
  uint32_t tab[256];
  int ret = RAR_RUN_FORMAT;
  int target_done = 0;
  int extracted = 0;
  int i;
  long long ex_total = 0;
  long long ex_done = 0;

  if(err && errcap) {
    err[0] = 0;
  }
  if(out_name && name_cap) {
    out_name[0] = 0;
  }
  if(out_size) {
    *out_size = 0;
  }
  if(!archive_path || !archive_path[0] || !out_dir || !out_dir[0] ||
     task_id <= 0) {
    snprintf(err, errcap, "ZIP 本地解压参数无效");
    return RAR_RUN_FORMAT;
  }
  fd = open(archive_path, O_RDONLY | O_BINARY);
  if(fd < 0) {
    snprintf(err, errcap, "打开压缩包失败: %s", strerror(errno));
    return RAR_RUN_IO;
  }
  if(fstat(fd, &st) != 0 || st.st_size <= 0) {
    snprintf(err, errcap, "压缩包为空或无法读取大小");
    close(fd);
    return RAR_RUN_FORMAT;
  }
  rc.fd = fd;
  rc.err = 0;
  reason[0] = 0;
  memset(&info, 0, sizeof(info));
  {
    int prc = zip_pick_pkg(local_fd_range_read, &rc, (long long)st.st_size,
                           &info, &entries, &entry_count, reason,
                           sizeof(reason));

    if(prc == RAR_PICK_NOPKG) {
      snprintf(err, errcap, "压缩包内无pkg文件（无 .pkg/.fpkg）");
      close(fd);
      return RAR_RUN_NOPKG;
    }
    if(prc != RAR_PICK_OK) {
      snprintf(err, errcap, "%.160s",
               reason[0] ? reason : "ZIP 压缩包解析失败");
      free(entries);
      close(fd);
      return RAR_RUN_FORMAT;
    }
  }
  if(local_pkg_reject_reason(&info, 1, err, errcap) != 0 ||
     !info.pkg_rel[0] || (size_t)snprintf(out_name, name_cap, "%s",
                                         info.pkg_rel) >= name_cap) {
    if(!err[0]) {
      snprintf(err, errcap, "压缩包内 pkg 路径异常");
    }
    free(entries);
    close(fd);
    return RAR_RUN_FORMAT;
  }

  crc32_table(tab);
  in_buf = (unsigned char *)malloc(ZIP_IN_CHUNK);
  dict = (unsigned char *)malloc(TINFL_LZ_DICT_SIZE);
  dec = tinfl_decompressor_alloc();
  if(!in_buf || !dict || !dec) {
    snprintf(err, errcap, "内存不足（ZIP 本地解压）");
    ret = RAR_RUN_IO;
    goto done;
  }
  /* 0.24.0：预计总解压字节用于页面进度百分比（只累计将被尝试的条目）。 */
  for(i = 0; i < entry_count; i++) {
    const zip_arc_entry *e = &entries[i];

    if(e->rel[0] && !e->is_dir && !e->encrypted && !e->unsupported &&
       (e->method == 0 || e->method == 8) && e->file_size > 0 &&
       ex_total <= (long long)0x7fffffffffffffffLL - e->file_size) {
      ex_total += e->file_size;
    }
  }
  if(g_extract_progress_cb) {
    g_extract_progress_cb(task_id, 0, ex_total);
  }

  for(i = 0; i < entry_count; i++) {
    zip_arc_entry *ent = &entries[i];
    int is_target;
    char final_path[1200];
    char tmp_path[1200];
    int out_fd = -1;
    int erc;

    if(g_extract_progress_cb) {
      g_extract_progress_cb(task_id, ex_done, ex_total);
    }
    if(!ent->rel[0]) {
      continue;
    }
    is_target = strcmp(ent->rel, info.pkg_rel) == 0;
    if(ent->is_dir) {
      if(ensure_dir_path(out_dir, ent->rel) != 0) {
        if(is_target) {
          snprintf(err, errcap, "创建解压目录失败: %s", strerror(errno));
          ret = RAR_RUN_IO;
          goto done;
        }
      }
      continue;
    }
    if(ent->encrypted || ent->unsupported ||
       (ent->method != 0 && ent->method != 8)) {
      if(is_target) {
        snprintf(err, errcap, "压缩包内 pkg 条目不被支持或已加密");
        ret = RAR_RUN_FORMAT;
        goto done;
      }
      boot_trace("ZIP 解压跳过不支持/加密条目 %s（m%d）", ent->rel,
                 ent->method);
      continue;
    }
    if(is_target && (ent->file_size != info.pkg_size)) {
      snprintf(err, errcap, "压缩包内 pkg 解压大小与预检不一致");
      ret = RAR_RUN_FORMAT;
      goto done;
    }
    if(ensure_parent_dirs(out_dir, ent->rel) != 0 ||
       join_out_path(out_dir, ent->rel, final_path, sizeof(final_path)) != 0) {
      if(is_target) {
        snprintf(err, errcap, "创建解压目录失败: %s", strerror(errno));
        ret = RAR_RUN_IO;
        goto done;
      }
      boot_trace("ZIP 解压跳过无法创建目录的条目 %s", ent->rel);
      continue;
    }
    tmp_path[0] = 0;
    if(is_target) {
      if(make_target_tmp_path(final_path, task_id, tmp_path,
                              sizeof(tmp_path)) != 0) {
        snprintf(err, errcap, "解压临时路径过长");
        ret = RAR_RUN_IO;
        goto done;
      }
      unlink(tmp_path);
      out_fd = open(tmp_path, O_RDWR | O_CREAT | O_TRUNC | O_BINARY, 0777);
    } else {
      out_fd = open(final_path, O_RDWR | O_CREAT | O_TRUNC | O_BINARY, 0777);
    }
    if(out_fd < 0 || fchmod(out_fd, 0777) != 0) {
      if(is_target) {
        snprintf(err, errcap, "创建解压文件失败: %s", strerror(errno));
        ret = RAR_RUN_IO;
        goto done;
      }
      boot_trace("ZIP 解压跳过无法写入的条目 %s：%s", ent->rel,
                 strerror(errno));
      if(out_fd >= 0) {
        close(out_fd);
      }
      continue;
    }
    if(ent->file_size > 0 && ftruncate(out_fd, (off_t)ent->file_size) != 0) {
      erc = RAR_RUN_IO;
      snprintf(aerr, sizeof(aerr), "预分配解压文件失败: %s", strerror(errno));
    } else {
      aerr[0] = 0;
      erc = zip_fd_entry_to_fd(&rc, ent, out_fd, in_buf, dict, dec, tab,
                               aerr, sizeof(aerr));
    }
    if(erc != RAR_RUN_OK) {
      close(out_fd);
      out_fd = -1;
      if(tmp_path[0]) {
        unlink(tmp_path);
      } else {
        unlink(final_path);
      }
      if(is_target) {
        snprintf(err, errcap, "%.150s", aerr[0] ? aerr : "解压 pkg 失败");
        ret = erc;
        goto done;
      }
      boot_trace("ZIP 解压跳过失败条目 %s：%s", ent->rel,
                 aerr[0] ? aerr : "数据错误");
      continue;
    }
    if(is_target) {
      if(fsync(out_fd) != 0) {
        close(out_fd);
        out_fd = -1;
        snprintf(err, errcap, "解压文件落盘失败: %s", strerror(errno));
        ret = RAR_RUN_IO;
        goto done;
      }
      close(out_fd);
      out_fd = -1;
      unlink(final_path);
      if(rename(tmp_path, final_path) != 0) {
        snprintf(err, errcap, "解压文件改名失败: %s", strerror(errno));
        ret = RAR_RUN_IO;
        goto done;
      }
      tmp_path[0] = 0;
      target_done = 1;
      extracted++;
      ex_done += ent->file_size;
      if(ex_done > ex_total) {
        ex_done = ex_total;
      }
    } else {
      close(out_fd);
      out_fd = -1;
      extracted++;
      ex_done += ent->file_size;
      if(ex_done > ex_total) {
        ex_done = ex_total;
      }
    }
  }

  if(!target_done) {
    snprintf(err, errcap, "ZIP 压缩包内未解出目标 pkg 条目");
    ret = RAR_RUN_FORMAT;
    goto done;
  }
  if(out_size) {
    *out_size = info.pkg_size;
  }
  boot_trace("下载完成后安装·先下载再解压（ZIP）: %s → %s（共解出 %d 个文件，"
             "最大 pkg %lld 字节，m%d）",
             archive_path, info.pkg_rel, extracted, info.pkg_size, info.method);
  ret = RAR_RUN_OK;

done:
  free(in_buf);
  free(dict);
  if(dec) {
    tinfl_decompressor_free(dec);
  }
  free(entries);
  close(fd);
  return ret;
}

/* libarchive 本地顺序读回调：按 64 KiB 块从本地 fd 顺序读给流式解析器。 */
typedef struct {
  int fd;
  long long pos;
  unsigned char buf[65536];
} la_local_src;

static la_ssize_t
la_local_read(struct archive *a, void *client_data, const void **buffer) {
  la_local_src *s = (la_local_src *)client_data;
  ssize_t n;

  (void)a;
  for(;;) {
    n = fd_pread(s->fd, s->buf, sizeof(s->buf), s->pos);
    if(n < 0 && errno == EINTR) {
      continue;
    }
    if(n < 0) {
      return -1;
    }
    break;
  }
  if(n == 0) {
    return 0;
  }
  s->pos += (long long)n;
  *buffer = s->buf;
  return (la_ssize_t)n;
}

static int
la_local_close(struct archive *a, void *client_data) {
  (void)a;
  (void)client_data;
  return ARCHIVE_OK;
}

int
rar_extract_local(const char *archive_path, const char *out_dir, int task_id,
                  char *out_name, size_t name_cap, long long *out_size,
                  char *err, size_t errcap) {
  local_rd_ctx rc;
  rar_pkg_info info;
  struct stat st;
  int fd = -1;
  struct archive *a = NULL;
  struct archive_entry *entry = NULL;
  la_local_src *lsrc = NULL;
  char reason[200];
  uint32_t tab[256];
  int target_done = 0;
  int extracted = 0;
  int ret = RAR_RUN_FORMAT;
  int drc;
  long long ex_total = 0;
  long long ex_done = 0;

  if(err && errcap) {
    err[0] = 0;
  }
  if(out_name && name_cap) {
    out_name[0] = 0;
  }
  if(out_size) {
    *out_size = 0;
  }
  if(!archive_path || !archive_path[0] || !out_dir || !out_dir[0] ||
     task_id <= 0) {
    snprintf(err, errcap, "RAR 本地解压参数无效");
    return RAR_RUN_FORMAT;
  }
  fd = open(archive_path, O_RDONLY | O_BINARY);
  if(fd < 0) {
    snprintf(err, errcap, "打开压缩包失败: %s", strerror(errno));
    return RAR_RUN_IO;
  }
  if(fstat(fd, &st) != 0 || st.st_size <= 0) {
    snprintf(err, errcap, "压缩包为空或无法读取大小");
    close(fd);
    return RAR_RUN_FORMAT;
  }
  rc.fd = fd;
  rc.err = 0;
  reason[0] = 0;
  memset(&info, 0, sizeof(info));
  {
    int prc = rar_pick_pkg(local_fd_range_read, &rc, (long long)st.st_size,
                           &info, reason, sizeof(reason));

    if(prc == RAR_PICK_NOPKG) {
      snprintf(err, errcap, "压缩包内无pkg文件（无 .pkg/.fpkg）");
      close(fd);
      return RAR_RUN_NOPKG;
    }
    if(prc != RAR_PICK_OK) {
      snprintf(err, errcap, "%.160s",
               reason[0] ? reason : "RAR 压缩包解析失败");
      close(fd);
      return RAR_RUN_FORMAT;
    }
  }
  if(local_pkg_reject_reason(&info, 0, err, errcap) != 0) {
    close(fd);
    return RAR_RUN_FORMAT;
  }
  if(!info.pkg_rel[0] ||
     (size_t)snprintf(out_name, name_cap, "%s", info.pkg_rel) >= name_cap) {
    snprintf(err, errcap, "压缩包内 pkg 路径异常");
    close(fd);
    return RAR_RUN_FORMAT;
  }
  /* 0.24.0：预计总解压字节（全包扫描累计值，至少按最大 pkg 计）。 */
  ex_total = info.all_unp_size > 0 ? info.all_unp_size : info.pkg_size;
  if(ex_total < 0) {
    ex_total = 0;
  }
  if(g_extract_progress_cb) {
    g_extract_progress_cb(task_id, 0, ex_total);
  }

  lsrc = (la_local_src *)calloc(1, sizeof(*lsrc));
  a = archive_read_new();
  if(!lsrc || !a) {
    snprintf(err, errcap, "内存不足（RAR 本地解压）");
    ret = RAR_RUN_IO;
    goto done;
  }
  lsrc->fd = fd;
  if(archive_read_support_filter_none(a) != ARCHIVE_OK ||
     archive_read_support_format_rar(a) != ARCHIVE_OK ||
     archive_read_support_format_rar5(a) != ARCHIVE_OK ||
     archive_read_open(a, lsrc, NULL, la_local_read, la_local_close) !=
       ARCHIVE_OK) {
    const char *ae = archive_error_string(a);

    snprintf(err, errcap, "打开 RAR 压缩流失败%s%s", ae ? "：" : "",
             ae ? ae : "");
    goto done;
  }

  crc32_table(tab);
  for(;;) {
    const char *pname;
    char rel[384];
    int rdir = 0;
    int ft;
    int is_target;
    long long esize;
    char final_path[1200];
    char tmp_path[1200];
    int efd = -1;
    long long pos = 0;
    uint32_t run_crc = 0;
    int bad = 0;
    int fatal = 0;

    drc = archive_read_next_header(a, &entry);
    if(drc == ARCHIVE_EOF) {
      break;
    }
    if(drc != ARCHIVE_OK && drc != ARCHIVE_WARN) {
      const char *ae = archive_error_string(a);

      snprintf(err, errcap, "读取 RAR 头失败%s%s", ae ? "：" : "",
               ae ? ae : "");
      goto done;
    }
    if(g_extract_progress_cb) {
      g_extract_progress_cb(task_id, ex_done, ex_total);
    }
    ft = archive_entry_filetype(entry);
    if(ft == AE_IFDIR || (archive_entry_mode(entry) & S_IFMT) == S_IFDIR) {
      pname = archive_entry_pathname_utf8(entry);
      if(!pname || !pname[0]) {
        pname = archive_entry_pathname(entry);
      }
      if(pname && pname[0] &&
         sanitize_rel_path((const unsigned char *)pname, strlen(pname), rel,
                           sizeof(rel), NULL) == 0) {
        (void)ensure_dir_path(out_dir, rel);
      }
      continue;
    }
    if(ft != 0 && ft != AE_IFREG) {
      (void)archive_read_data_skip(a);
      continue;
    }
    pname = archive_entry_pathname_utf8(entry);
    if(!pname || !pname[0]) {
      pname = archive_entry_pathname(entry);
    }
    if(!pname || !pname[0] ||
       sanitize_rel_path((const unsigned char *)pname, strlen(pname), rel,
                         sizeof(rel), &rdir) != 0 ||
       rdir) {
      (void)archive_read_data_skip(a);
      continue;
    }
    esize = (long long)archive_entry_size(entry);
    if(esize < 0) {
      (void)archive_read_data_skip(a);
      continue;
    }
    is_target = (strcmp(rel, info.pkg_rel) == 0);
    if(is_target && (esize != info.pkg_size ||
                     archive_entry_is_encrypted(entry) ||
                     archive_entry_is_data_encrypted(entry))) {
      /* 同名但大小不符/加密的条目跳过，继续找后面的候选 */
      (void)archive_read_data_skip(a);
      continue;
    }
    if(!is_target && (archive_entry_is_encrypted(entry) ||
                      archive_entry_is_data_encrypted(entry))) {
      boot_trace("RAR 解压跳过加密条目 %s", rel);
      (void)archive_read_data_skip(a);
      continue;
    }
    if(ensure_parent_dirs(out_dir, rel) != 0 ||
       join_out_path(out_dir, rel, final_path, sizeof(final_path)) != 0) {
      if(is_target) {
        snprintf(err, errcap, "创建解压目录失败: %s", strerror(errno));
        ret = RAR_RUN_IO;
        goto done;
      }
      boot_trace("RAR 解压跳过无法创建目录的条目 %s", rel);
      (void)archive_read_data_skip(a);
      continue;
    }
    tmp_path[0] = 0;
    if(is_target) {
      if(make_target_tmp_path(final_path, task_id, tmp_path,
                              sizeof(tmp_path)) != 0) {
        snprintf(err, errcap, "解压临时路径过长");
        ret = RAR_RUN_IO;
        goto done;
      }
      unlink(tmp_path);
      efd = open(tmp_path, O_RDWR | O_CREAT | O_TRUNC | O_BINARY, 0777);
    } else {
      efd = open(final_path, O_RDWR | O_CREAT | O_TRUNC | O_BINARY, 0777);
    }
    if(efd < 0 || fchmod(efd, 0777) != 0 ||
       (esize > 0 && ftruncate(efd, (off_t)esize) != 0)) {
      if(is_target) {
        snprintf(err, errcap, "创建解压文件失败: %s", strerror(errno));
        if(efd >= 0) {
          close(efd);
        }
        if(tmp_path[0]) {
          unlink(tmp_path);
        }
        ret = RAR_RUN_IO;
        goto done;
      }
      boot_trace("RAR 解压跳过无法写入的条目 %s：%s", rel, strerror(errno));
      if(efd >= 0) {
        close(efd);
      }
      (void)archive_read_data_skip(a);
      continue;
    }

    for(;;) {
      const void *blk = NULL;
      size_t blksz = 0;
      la_int64_t blkoff = 0;
      long long endp;

      drc = archive_read_data_block(a, &blk, &blksz, &blkoff);
      if(drc == ARCHIVE_EOF) {
        break;
      }
      if(drc != ARCHIVE_OK) {
        const char *ae = archive_error_string(a);

        if(is_target) {
          snprintf(err, errcap, "RAR 解压失败%s%s", ae ? "：" : "",
                   ae ? ae : "（包可能损坏）");
          ret = RAR_RUN_FORMAT;
          fatal = 1;
        } else {
          boot_trace("RAR 解压跳过失败条目 %s%s%s", rel, ae ? "：" : "",
                     ae ? ae : "");
          bad = 1;
        }
        break;
      }
      if(blkoff < 0 || blksz > (size_t)0x7fffffff) {
        if(is_target) {
          snprintf(err, errcap, "RAR 解压数据块偏移异常");
          ret = RAR_RUN_FORMAT;
          fatal = 1;
        } else {
          bad = 1;
        }
        break;
      }
      endp = (long long)blkoff + (long long)blksz;
      if(endp > esize) {
        if(is_target) {
          snprintf(err, errcap, "RAR 解压字节超出声明大小");
          ret = RAR_RUN_FORMAT;
          fatal = 1;
        } else {
          bad = 1;
        }
        break;
      }
      if(pwrite_all(efd, blk, blksz, (long long)blkoff) != 0) {
        if(is_target) {
          snprintf(err, errcap, "写入解压文件失败: %s", strerror(errno));
          ret = RAR_RUN_IO;
          fatal = 1;
        } else {
          bad = 1;
        }
        break;
      }
      run_crc = crc32_upd(tab, run_crc, (const unsigned char *)blk, blksz);
      if(endp > pos) {
        pos = endp;
      }
    }

    if(is_target) {
      if(fatal) {
        close(efd);
        if(tmp_path[0]) {
          unlink(tmp_path);
        }
        goto done;
      }
      if(bad || pos != info.pkg_size ||
         (info.has_crc && run_crc != info.crc32)) {
        if(bad) {
          snprintf(err, errcap, "RAR 解压 pkg 失败");
        } else if(pos != info.pkg_size) {
          snprintf(err, errcap, "RAR 解压字节数与声明不符（实解 %lld，应为 %lld）",
                   pos, info.pkg_size);
        } else {
          snprintf(err, errcap,
                   "RAR 解压 CRC32 不符（实算 %08x，头记录 %08x）",
                   run_crc, info.crc32);
        }
        close(efd);
        if(tmp_path[0]) {
          unlink(tmp_path);
        }
        ret = RAR_RUN_FORMAT;
        goto done;
      }
      if(fsync(efd) != 0) {
        snprintf(err, errcap, "解压文件落盘失败: %s", strerror(errno));
        close(efd);
        if(tmp_path[0]) {
          unlink(tmp_path);
        }
        ret = RAR_RUN_IO;
        goto done;
      }
      close(efd);
      unlink(final_path);
      if(rename(tmp_path, final_path) != 0) {
        snprintf(err, errcap, "解压文件改名失败: %s", strerror(errno));
        unlink(tmp_path);
        ret = RAR_RUN_IO;
        goto done;
      }
      target_done = 1;
      extracted++;
      ex_done += esize;
      if(ex_done > ex_total) {
        ex_done = ex_total;
      }
    } else {
      close(efd);
      if(bad || pos != esize) {
        unlink(final_path);
        boot_trace("RAR 解压丢弃不完整条目 %s（%lld/%lld 字节）", rel, pos,
                   esize);
      } else {
        extracted++;
        ex_done += esize;
        if(ex_done > ex_total) {
          ex_done = ex_total;
        }
      }
    }
  }

  if(!target_done) {
    snprintf(err, errcap, "RAR 压缩包内未解出目标 pkg 条目");
    ret = RAR_RUN_FORMAT;
    goto done;
  }
  if(out_size) {
    *out_size = info.pkg_size;
  }
  boot_trace("下载完成后安装·先下载再解压（RAR）: %s → %s（共解出 %d 个文件，"
             "最大 pkg %lld 字节，m%d）",
             archive_path, info.pkg_rel, extracted, info.pkg_size, info.method);
  ret = RAR_RUN_OK;

done:
  if(a) {
    archive_read_free(a);
  }
  free(lsrc);
  close(fd);
  return ret;
}

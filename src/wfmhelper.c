#include "wfmhelper.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------ protocol helpers */

static void
be16_put(unsigned char *p, unsigned int v) {
  p[0] = (unsigned char)((v >> 8) & 0xffu);
  p[1] = (unsigned char)(v & 0xffu);
}

static unsigned int
be16_get(const unsigned char *p) {
  return ((unsigned int)p[0] << 8) | (unsigned int)p[1];
}

static void
be32_put(unsigned char *p, uint32_t v) {
  p[0] = (unsigned char)(v >> 24);
  p[1] = (unsigned char)(v >> 16);
  p[2] = (unsigned char)(v >> 8);
  p[3] = (unsigned char)v;
}

static uint32_t
be32_get(const unsigned char *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void
be64_put(unsigned char *p, uint64_t v) {
  be32_put(p, (uint32_t)(v >> 32));
  be32_put(p + 4, (uint32_t)v);
}

void
wfm_frame_encode_header(unsigned char *out, unsigned short type,
                        unsigned int payload_size,
                        unsigned long long request_id) {
  if(!out) {
    return;
  }
  memcpy(out, "W7HP", 4);
  be16_put(out + 4, type);
  be16_put(out + 6, 0);
  be32_put(out + 8, (uint32_t)payload_size);
  be64_put(out + 12, (uint64_t)request_id);
}

int
wfm_frame_decode_header(const unsigned char *in, unsigned short *type,
                        unsigned int *payload_size,
                        unsigned long long *request_id) {
  if(!in || memcmp(in, "W7HP", 4) != 0) {
    return -1;
  }
  if(type) {
    *type = (unsigned short)be16_get(in + 4);
  }
  if(payload_size) {
    *payload_size = (unsigned int)be32_get(in + 8);
  }
  if(request_id) {
    *request_id = ((unsigned long long)be32_get(in + 12) << 32) |
                  (unsigned long long)be32_get(in + 16);
  }
  return 0;
}

static unsigned char *
build_extract_payload_ex(const char *source, const char *dest_dir,
                         const char *password, int overwrite,
                         unsigned int wait_ms,
                         const unsigned long long *vol_sizes, int vol_count,
                         unsigned int *out_size) {
  size_t plen, slen, dlen, total, extra = 0;
  unsigned char *p;
  size_t o;
  int i;

  if(out_size) {
    *out_size = 0;
  }
  if(!source || !source[0] || !dest_dir || !dest_dir[0]) {
    return NULL;
  }
  plen = password ? strlen(password) : 0;
  slen = strlen(source);
  dlen = strlen(dest_dir);
  if(plen > WFM_HELPER_MAX_PASSWORD || slen > WFM_HELPER_MAX_PATH ||
     dlen > WFM_HELPER_MAX_PATH) {
    return NULL;
  }
  if(vol_count < 0 || vol_count > 4096 ||
     (vol_count > 0 && (!vol_sizes || !wait_ms))) {
    return NULL;
  }
  if(wait_ms) {
    extra += 8u + 4u; /* TLV id=3 waitMs */
    if(vol_count > 0) {
      extra += 8u + (size_t)vol_count * 8u; /* TLV id=4 volumeSizes */
    }
  }
  /* 16 固定头 + 密码 + 8 项长度 + source + dest + 9 TLV(id/len/value) + 扩展。 */
  total = 16u + plen + 8u + slen + dlen + 9u + extra;
  if(total > WFM_HELPER_MAX_PAYLOAD || total > 0xffffffffu) {
    return NULL;
  }
  p = (unsigned char *)malloc(total);
  if(!p) {
    return NULL;
  }
  be32_put(p, 0u); /* 保留字段，必须为 0 */
  be32_put(p + 4, (uint32_t)plen);
  be32_put(p + 8, 1u); /* 单个压缩包条目 */
  be32_put(p + 12, 0u);
  o = 16u;
  if(plen) {
    memcpy(p + o, password, plen);
    o += plen;
  }
  be32_put(p + o, (uint32_t)slen);
  be32_put(p + o + 4, (uint32_t)dlen);
  o += 8u;
  memcpy(p + o, source, slen);
  o += slen;
  memcpy(p + o, dest_dir, dlen);
  o += dlen;
  /* 可选扩展字段 1：覆盖批准（1 字节）。始终携带，值 0/1。 */
  be32_put(p + o, 1u);
  be32_put(p + o + 4, 1u);
  o += 8u;
  p[o] = overwrite ? 1u : 0u;
  o++;
  /* 0.25.0 可选扩展字段 3（等待毫秒）与 4（各卷大小，大端 u64）。 */
  if(wait_ms) {
    be32_put(p + o, 3u);
    be32_put(p + o + 4, 4u);
    o += 8u;
    be32_put(p + o, (uint32_t)wait_ms);
    o += 4u;
    if(vol_count > 0) {
      be32_put(p + o, 4u);
      be32_put(p + o + 4, (uint32_t)vol_count * 8u);
      o += 8u;
      for(i = 0; i < vol_count; i++) {
        be64_put(p + o, (uint64_t)vol_sizes[i]);
        o += 8u;
      }
    }
  }
  if(out_size) {
    *out_size = (unsigned int)o;
  }
  return p;
}

unsigned char *
wfm_build_extract_payload(const char *source, const char *dest_dir,
                          const char *password, int overwrite,
                          unsigned int *out_size) {
  return build_extract_payload_ex(source, dest_dir, password, overwrite, 0u,
                                  NULL, 0, out_size);
}

unsigned char *
wfm_build_extract_stream_payload(const char *source, const char *dest_dir,
                                 const char *password, int overwrite,
                                 unsigned int wait_ms,
                                 const unsigned long long *vol_sizes,
                                 int vol_count, unsigned int *out_size) {
  return build_extract_payload_ex(source, dest_dir, password, overwrite,
                                  wait_ms, vol_sizes, vol_count, out_size);
}

#ifndef _WIN32

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* 0.25.0 B2：内嵌 helper（raw deflate 压缩，miniz tinfl 一次性解压）。 */
#include "helper_embed.h"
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

#define WFM_MSG_PING 1u
#define WFM_MSG_PONG 2u
#define WFM_MSG_EXTRACT 10u
#define WFM_MSG_CANCEL 11u
#define WFM_MSG_ACK_TASK 15u
#define WFM_MSG_QUERY_CAPS 16u
#define WFM_MSG_ACCEPTED 20u
#define WFM_MSG_PROGRESS 21u
#define WFM_MSG_CURRENT_FILE 22u
#define WFM_MSG_PASSWORD_REQUIRED 23u
#define WFM_MSG_DONE 24u
#define WFM_MSG_ERROR 25u
#define WFM_MSG_CAPS 28u
#define WFM_MSG_EXTRACT_STREAM 30u

#define WFM_HELPER_ELF "/data/wfm/wfm-7zip-helper.elf"
#define WFM_ELFLDR_PORT 9021
#define WFM_MAX_ELF_SIZE (128LL * 1024LL * 1024LL)

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static pthread_mutex_t g_launch_lock = PTHREAD_MUTEX_INITIALIZER;

static const char *
helper_socket_path(void) {
#if defined(__linux__)
  const char *env = getenv("PAN_DL_WFM_SOCKET");

  if(env && env[0]) {
    return env;
  }
  return "/tmp/wfm-7zip-helper.sock";
#else
  /* PS5 固定路径，与 wfm-7zip-helper 的 WFM_HELPER_SOCKET 一致。 */
  return "/system_tmp/wfm-7zip-helper.sock";
#endif
}

/* 0.17.7：PS5 上 helper 不一定在 WFM 文档写的 /data/wfm/ 下；Payload Manager、
 * etaHEN、nexHEN、ps5-payloads、autoloader 等安装目录都可能。先按常见路径
 * 逐个核对有效 ELF，再对常见 payload 根目录做有深度/数量上限的扫描，最后浅扫
 * /data 兜底。选中的路径记录在 g_found_elf 供调用方写日志。 */
static const char *const g_helper_candidates[] = {
    "/data/wfm/wfm-7zip-helper.elf",
    "/data/wfm/wfm-7zip-helper/wfm-7zip-helper.elf",
    "/data/pldmgr/payloads/local/wfm-7zip-helper.elf",
    "/data/pldmgr/payloads/local/wfm-7zip-helper/wfm-7zip-helper.elf",
    "/data/pldmgr/payloads/repo/wfm-7zip-helper.elf",
    "/data/pldmgr/payloads/repo/wfm-7zip-helper/wfm-7zip-helper.elf",
    "/data/pldmgr/payloads/wfm-7zip-helper.elf",
    "/data/etaHEN/payloads/wfm-7zip-helper.elf",
    "/data/ps5-payloads/wfm-7zip-helper.elf",
    "/data/payloads/wfm-7zip-helper.elf",
    "/data/ps5_autoloader/wfm-7zip-helper.elf",
    "/data/nexHEN/payloads/wfm-7zip-helper.elf",
    "/data/nexHEN/plugins/wfm-7zip-helper.elf",
    "/data/GoldHEN/wfm-7zip-helper.elf",
    "/data/homebrew/wfm-7zip-helper.elf",
};

static const char *const g_helper_roots[] = {
    "/data/pldmgr/payloads",
    "/data/etaHEN/payloads",
    "/data/nexHEN/payloads",
    "/data/nexHEN/plugins",
    "/data/ps5-payloads",
    "/data/payloads",
    "/data/ps5_autoloader",
    "/data/GoldHEN",
    "/data/homebrew",
    "/data/wfm",
};

static char g_found_elf[1024];

/* 0.19.0：Payload Manager 会把同一件 payload 存成带版本号的文件名，例如
 * /data/pldmgr/payloads/local/wfm/wfm-7zip-helper-v26.06-1.elf。
 * 只认精确的 wfm-7zip-helper.elf 会漏掉这种安装方式；这里统一按前缀
 * wfm-7zip-helper（忽略大小写）且以 .elf 结尾来识别。 */
static int
helper_name_match(const char *name) {
  static const char prefix[] = "wfm-7zip-helper";
  size_t plen = sizeof(prefix) - 1;
  size_t n;
  size_t i;

  if(!name) {
    return 0;
  }
  n = strlen(name);
  if(n < plen + 4) {
    return 0;
  }
  for(i = 0; i < plen; i++) {
    char c = name[i];

    if(c >= 'A' && c <= 'Z') {
      c = (char)(c - 'A' + 'a');
    }
    if(c != prefix[i]) {
      return 0;
    }
  }
  {
    const char *tail = name + n - 4;

    for(i = 0; i < 4; i++) {
      char c = tail[i];

      if(c >= 'A' && c <= 'Z') {
        c = (char)(c - 'A' + 'a');
      }
      if(c != ".elf"[i]) {
        return 0;
      }
    }
  }
  return 1;
}

const char *
wfm_helper_elf_found(void) {
  return g_found_elf;
}

static int
elf_file_ok(const char *path) {
  struct stat st;
  unsigned char magic[4];
  ssize_t n;
  int fd;

  if(!path || !path[0]) {
    return 0;
  }
  fd = open(path, O_RDONLY);
  if(fd < 0) {
    return 0;
  }
  if(fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 4 ||
     (long long)st.st_size > WFM_MAX_ELF_SIZE) {
    close(fd);
    return 0;
  }
  n = read(fd, magic, sizeof(magic));
  if(n != (ssize_t)sizeof(magic) ||
     memcmp(magic, "\x7f" "ELF", 4) != 0) {
    close(fd);
    return 0;
  }
  close(fd);
  return 1;
}

static int
scan_dir_for_helper(const char *dir, int depth, int *budget, char *out,
                    size_t cap) {
  DIR *d;
  struct dirent *de;

  if(!dir || !dir[0] || depth < 0 || !budget || *budget <= 0) {
    return 0;
  }
  d = opendir(dir);
  if(!d) {
    return 0;
  }
  while((de = readdir(d)) != NULL) {
    char path[1024];
    struct stat st;
    int n;

    if(strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
      continue;
    }
    n = snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
    if(n <= 0 || (size_t)n >= sizeof(path)) {
      continue;
    }
    if(helper_name_match(de->d_name) && elf_file_ok(path)) {
      snprintf(out, cap, "%s", path);
      closedir(d);
      return 1;
    }
    if(depth > 0 && lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
      (*budget)--;
      if(scan_dir_for_helper(path, depth - 1, budget, out, cap)) {
        closedir(d);
        return 1;
      }
    }
  }
  closedir(d);
  return 0;
}

static int
find_helper_elf(char *out, size_t cap) {
  size_t i;
  int budget;

  g_found_elf[0] = 0;
  if(!out || !cap) {
    return -1;
  }
  out[0] = 0;
#if defined(__linux__)
  {
    const char *env = getenv("PAN_DL_WFM_ELF");

    if(env && env[0]) {
      snprintf(out, cap, "%s", env);
      snprintf(g_found_elf, sizeof(g_found_elf), "%s", env);
      return 0;
    }
  }
#endif
  for(i = 0; i < sizeof(g_helper_candidates) / sizeof(g_helper_candidates[0]);
      i++) {
    if(elf_file_ok(g_helper_candidates[i])) {
      snprintf(out, cap, "%s", g_helper_candidates[i]);
      snprintf(g_found_elf, sizeof(g_found_elf), "%s", out);
      return 0;
    }
  }
  budget = 200;
  for(i = 0; i < sizeof(g_helper_roots) / sizeof(g_helper_roots[0]); i++) {
    if(scan_dir_for_helper(g_helper_roots[i], 2, &budget, out, cap)) {
      snprintf(g_found_elf, sizeof(g_found_elf), "%s", out);
      return 0;
    }
  }
  budget = 150;
  if(scan_dir_for_helper("/data", 2, &budget, out, cap)) {
    snprintf(g_found_elf, sizeof(g_found_elf), "%s", out);
    return 0;
  }
  return -1;
}

static void
set_err(char *err, size_t cap, const char *msg) {
  if(err && cap) {
    snprintf(err, cap, "%s", msg ? msg : "");
  }
}

static int
send_all(int fd, const void *buf, size_t len) {
  const unsigned char *p = (const unsigned char *)buf;

  while(len > 0) {
    ssize_t n = send(fd, p, len, MSG_NOSIGNAL);

    if(n < 0) {
      if(errno == EINTR) {
        continue;
      }
      return -1;
    }
    if(n == 0) {
      errno = EPIPE;
      return -1;
    }
    p += (size_t)n;
    len -= (size_t)n;
  }
  return 0;
}

/* 1 readable/writable, 0 timeout, -1 error. EINTR counts as timeout so the
 * caller's loop can re-check cancellation and retry. */
static int
wait_fd(int fd, int want_write, int timeout_ms) {
  fd_set set;
  struct timeval tv;
  int rc;

  FD_ZERO(&set);
  FD_SET(fd, &set);
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
  rc = select(fd + 1, want_write ? NULL : &set, want_write ? &set : NULL,
              NULL, &tv);
  if(rc < 0 && errno == EINTR) {
    return 0;
  }
  if(rc <= 0) {
    return rc;
  }
  return 1;
}

static long long
mono_ms(void) {
  struct timespec ts;

  if(clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return -1;
  }
  return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int
recv_exact_timed(int fd, unsigned char *buf, size_t need, int timeout_ms) {
  size_t got = 0;
  long long deadline = mono_ms();

  if(deadline >= 0) {
    deadline += timeout_ms;
  }
  while(got < need) {
    int waitms = timeout_ms;
    int ready;
    ssize_t n;

    if(deadline >= 0) {
      long long now = mono_ms();
      long long left = deadline - now;

      if(left <= 0) {
        errno = ETIMEDOUT;
        return -1;
      }
      waitms = left > timeout_ms ? timeout_ms : (int)left;
    }
    ready = wait_fd(fd, 0, waitms);
    if(ready < 0) {
      return -1;
    }
    if(ready == 0) {
      continue;
    }
    n = recv(fd, buf + got, need - got, 0);
    if(n == 0) {
      errno = EPIPE;
      return -1;
    }
    if(n < 0) {
      if(errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        continue;
      }
      return -1;
    }
    got += (size_t)n;
  }
  return 0;
}

static int
send_frame(int fd, unsigned int type, unsigned long long request_id,
           const void *payload, unsigned int payload_size) {
  unsigned char header[WFM_FRAME_HEADER_SIZE];

  if(payload_size > WFM_HELPER_MAX_PAYLOAD ||
     (payload_size && !payload)) {
    errno = EINVAL;
    return -1;
  }
  wfm_frame_encode_header(header, (unsigned short)type, payload_size,
                          request_id);
  if(send_all(fd, header, sizeof(header)) != 0) {
    return -1;
  }
  if(payload_size && send_all(fd, payload, payload_size) != 0) {
    return -1;
  }
  return 0;
}

static int
connect_helper_socket(void) {
  struct sockaddr_un addr;
  const char *path = helper_socket_path();
  const size_t path_len = strlen(path);
  struct timeval tv;
  socklen_t addr_len;
  int fd;

  if(path_len == 0 || path_len >= sizeof(addr.sun_path)) {
    errno = ENAMETOOLONG;
    return -1;
  }
  fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if(fd < 0) {
    return -1;
  }
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path, path, path_len + 1);
#if defined(__linux__)
  addr_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + path_len + 1);
#else
  addr.sun_len = (unsigned char)SUN_LEN(&addr);
  addr_len = addr.sun_len;
#endif
  if(connect(fd, (struct sockaddr *)&addr, addr_len) != 0) {
    int e = errno;

    close(fd);
    errno = e;
    return -1;
  }
  tv.tv_sec = 0;
  tv.tv_usec = 250000;
  (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  return fd;
}

static int
ping_helper(int fd) {
  unsigned char header[WFM_FRAME_HEADER_SIZE];
  unsigned short type = 0;
  unsigned int psize = 0;
  unsigned long long rid = 0;

  if(send_frame(fd, WFM_MSG_PING, 0, NULL, 0) != 0) {
    return -1;
  }
  if(wait_fd(fd, 0, 1000) != 1) {
    return -1;
  }
  if(recv_exact_timed(fd, header, sizeof(header), 1000) != 0) {
    return -1;
  }
  if(wfm_frame_decode_header(header, &type, &psize, &rid) != 0 ||
     type != WFM_MSG_PONG || header[6] != 0 || header[7] != 0 || rid != 0 ||
     psize != 0) {
    return -1;
  }
  return 0;
}

static int
helper_probe_raw(void) {
  int fd = connect_helper_socket();
  int rc;

  if(fd < 0) {
    return -1;
  }
  rc = ping_helper(fd);
  close(fd);
  return rc == 0 ? 0 : -2;
}

int
wfm_helper_probe(void) {
  return helper_probe_raw();
}

/* 0.25.0 B2：把内嵌的 helper（raw deflate）解压写到固定路径后交给 ELF loader。
 * 内嵌版本带流式等卷能力；没有内嵌时返回 -1，由调用方退回查找本机 helper。 */
#if defined(__linux__)
#define WFM_EMBED_HELPER_PATH "/tmp/pan-dl-wfm-7zip-helper.elf"
#else
#define WFM_EMBED_HELPER_PATH "/data/pan-dl/wfm-7zip-helper.elf"
#endif

static void
mkdir_parents(const char *path) {
  char tmp[600];
  char *p;
  size_t n = strlen(path);

  if(n == 0 || n >= sizeof(tmp)) {
    return;
  }
  memcpy(tmp, path, n + 1);
  p = strrchr(tmp, '/');
  if(!p || p == tmp) {
    return;
  }
  *p = 0;
  for(p = tmp + 1; *p; p++) {
    if(*p == '/') {
      *p = 0;
      (void)mkdir(tmp, 0755);
      *p = '/';
    }
  }
  (void)mkdir(tmp, 0755);
}

static int
release_embedded_helper(char *out, size_t cap, char *err, size_t errcap) {
  unsigned long csize = 0;
  unsigned long rsize;
  const unsigned char *img;
  unsigned char *buf;
  size_t got;
  size_t off;
  char tmp[1100];
  int fd;

  img = pan_dl_helper_image(&csize);
  rsize = pan_dl_helper_raw_size();
  if(!img || csize == 0 || rsize == 0 ||
     (unsigned long long)rsize > 128ULL * 1024ULL * 1024ULL) {
    return -1;
  }
  if(cap == 0 || sizeof(WFM_EMBED_HELPER_PATH) > cap) {
    return -1;
  }
  buf = (unsigned char *)malloc((size_t)rsize);
  if(!buf) {
    set_err(err, errcap, "内存不足（解压内嵌 helper）");
    return -1;
  }
  got = tinfl_decompress_mem_to_mem(buf, (size_t)rsize, img, (size_t)csize, 0);
  if(got != (size_t)rsize) {
    free(buf);
    set_err(err, errcap, "内嵌 helper 解压失败");
    return -1;
  }
  snprintf(out, cap, "%s", WFM_EMBED_HELPER_PATH);
  mkdir_parents(out);
  snprintf(tmp, sizeof(tmp), "%s.tmp", out);
  fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0755);
  if(fd < 0) {
    free(buf);
    set_err(err, errcap, "写入内嵌 helper 失败");
    return -1;
  }
  for(off = 0; off < got;) {
    ssize_t n = write(fd, buf + off, got - off);

    if(n < 0 && errno == EINTR) {
      continue;
    }
    if(n <= 0) {
      close(fd);
      unlink(tmp);
      free(buf);
      set_err(err, errcap, "写入内嵌 helper 失败");
      return -1;
    }
    off += (size_t)n;
  }
  if(close(fd) != 0 || rename(tmp, out) != 0) {
    unlink(tmp);
    free(buf);
    set_err(err, errcap, "保存内嵌 helper 失败");
    return -1;
  }
  free(buf);
  snprintf(g_found_elf, sizeof(g_found_elf), "%s", out);
  return 0;
}

static int
send_helper_elf(char *err, size_t cap) {
  char found[1024];
  const char *path = found;
  struct sockaddr_in addr;
  struct stat st;
  struct timeval tv;
  unsigned char buf[16384];
  unsigned char magic[4];
  int sfd = -1;
  int fd = -1;
  int rc = -1;

  /* 0.25.0：优先释放并加载内嵌 helper；没有内嵌（或释放失败）再找本机的。 */
  if(release_embedded_helper(found, sizeof(found), err, cap) != 0 &&
     find_helper_elf(found, sizeof(found)) != 0) {
    set_err(err, cap,
            "未找到 wfm-7zip-helper*.elf（已查 /data/wfm、/data/pldmgr/payloads、"
            "/data/etaHEN/payloads 等，可放到 /data/wfm/）");
    return -1;
  }
  fd = open(path, O_RDONLY);
  if(fd < 0) {
    char msg[320];

    snprintf(msg, sizeof(msg), "未找到 %s（%s）", path, strerror(errno));
    set_err(err, cap, msg);
    return -1;
  }
  if(fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    set_err(err, cap, "helper ELF 不是普通文件");
    goto done;
  }
  if(st.st_size < 4 || (long long)st.st_size > WFM_MAX_ELF_SIZE) {
    set_err(err, cap, "helper ELF 大小异常");
    goto done;
  }
  {
    ssize_t n = read(fd, magic, sizeof(magic));

    if(n != (ssize_t)sizeof(magic) || memcmp(magic, "\x7f" "ELF", 4) != 0) {
      set_err(err, cap, "helper 文件不是有效 ELF");
      goto done;
    }
  }
  if(lseek(fd, 0, SEEK_SET) < 0) {
    set_err(err, cap, "helper ELF 无法回卷读取");
    goto done;
  }

  sfd = socket(AF_INET, SOCK_STREAM, 0);
  if(sfd < 0) {
    set_err(err, cap, "创建到 ELF 加载器的连接失败");
    goto done;
  }
  tv.tv_sec = 10;
  tv.tv_usec = 0;
  (void)setsockopt(sfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(WFM_ELFLDR_PORT);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if(connect(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    char msg[320];

    snprintf(msg, sizeof(msg),
             "无法连接 ELF 加载器 127.0.0.1:%d（%s；请确认本机 ELF loader 正在运行，"
             "或先在 Payload Manager 手动启动一次 wfm-7zip-helper 后点继续）",
             WFM_ELFLDR_PORT, strerror(errno));
    set_err(err, cap, msg);
    goto done;
  }
  {
    off_t remaining = st.st_size;

    while(remaining > 0) {
      size_t want = remaining < (off_t)sizeof(buf) ? (size_t)remaining
                                                   : sizeof(buf);
      ssize_t n = read(fd, buf, want);

      if(n < 0 && errno == EINTR) {
        continue;
      }
      if(n <= 0) {
        set_err(err, cap, "读取 helper ELF 失败");
        goto done;
      }
      if(send_all(sfd, buf, (size_t)n) != 0) {
        set_err(err, cap, "把 helper ELF 发送到 ELF 加载器失败");
        goto done;
      }
      remaining -= (off_t)n;
    }
  }
  (void)shutdown(sfd, SHUT_WR);
  rc = 0;

done:
  if(sfd >= 0) {
    close(sfd);
  }
  if(fd >= 0) {
    close(fd);
  }
  return rc;
}

int
wfm_helper_ensure(char *err, size_t cap) {
  int prc;
  int i;
  int rc = -1;

  if(err && cap) {
    err[0] = 0;
  }
  g_found_elf[0] = 0;
  pthread_mutex_lock(&g_launch_lock);
  prc = helper_probe_raw();
  if(prc == 0) {
    rc = 0;
    goto out;
  }
  if(prc == -2) {
    set_err(err, cap,
            "helper socket 已连上但无有效 PONG，保留现有进程不重启");
    goto out;
  }
  if(send_helper_elf(err, cap) != 0) {
    goto out;
  }
  for(i = 0; i < 50; i++) {
    usleep(100000);
    prc = helper_probe_raw();
    if(prc == 0) {
      rc = 0;
      goto out;
    }
    if(prc == -2) {
      set_err(err, cap, "helper 已启动但 PING 无有效 PONG");
      goto out;
    }
  }
  set_err(err, cap, "helper ELF 已发送但 5 秒内未就绪");

out:
  pthread_mutex_unlock(&g_launch_lock);
  return rc;
}

static void
copy_clean(char *dst, size_t cap, const unsigned char *src, size_t len) {
  size_t i;
  size_t o = 0;

  if(!cap) {
    return;
  }
  for(i = 0; i < len && o + 1 < cap; i++) {
    unsigned char c = src[i];

    if(c < 0x20 || c == 0x7f) {
      c = ' ';
    }
    dst[o++] = (char)c;
  }
  dst[o] = 0;
}

/* 等待一帧的 20 字节头部；期间每 250 ms 检查一次取消，确认取消后发送一次
 * CANCEL。返回 1 读到完整头，0 对端有序关闭，-1 读错误/超时异常。 */
static int
recv_header_wait(int fd, unsigned char header[WFM_FRAME_HEADER_SIZE],
                 unsigned long long job_id, const wfm_extract_cb *cb,
                 int *cancel_sent) {
  size_t got = 0;
  long long cancel_ms = 0;

  while(got < WFM_FRAME_HEADER_SIZE) {
    int ready;
    ssize_t n;

    if(cb && cb->cancel && cb->cancel(cb->ctx)) {
      if(!*cancel_sent) {
        (void)send_frame(fd, WFM_MSG_CANCEL, job_id, NULL, 0);
        *cancel_sent = 1;
        cancel_ms = mono_ms();
      } else if(cancel_ms > 0) {
        long long now = mono_ms();

        /* helper 没在 10 秒内回应取消：不再无限等，按已取消返回。 */
        if(now > 0 && now - cancel_ms > 10000) {
          return 0;
        }
      }
    }
    ready = wait_fd(fd, 0, 250);
    if(ready < 0) {
      return -1;
    }
    if(ready == 0) {
      continue;
    }
    n = recv(fd, header + got, WFM_FRAME_HEADER_SIZE - got, 0);
    if(n == 0) {
      return 0;
    }
    if(n < 0) {
      if(errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        continue;
      }
      return -1;
    }
    got += (size_t)n;
  }
  return 1;
}

static int
extract_common(unsigned int msg_type, const char *source,
               const char *dest_dir, unsigned long long job_id,
               const char *password, int overwrite, unsigned int wait_ms,
               const unsigned long long *vol_sizes, int vol_count,
               const wfm_extract_cb *cb, char *code, size_t code_cap,
               char *message, size_t msg_cap) {
  unsigned char *req = NULL;
  unsigned int req_size = 0;
  unsigned char *payload = NULL;
  unsigned char header[WFM_FRAME_HEADER_SIZE];
  int fd = -1;
  int ret = WFM_HLP_IO;
  int cancel_sent = 0;
  int ack_sent = 0;

  if(code && code_cap) {
    code[0] = 0;
  }
  if(message && msg_cap) {
    message[0] = 0;
  }
  req = build_extract_payload_ex(source, dest_dir, password, overwrite,
                                 wait_ms, vol_sizes, vol_count, &req_size);
  if(!req) {
    if(code && code_cap) {
      snprintf(code, code_cap, "invalid_request");
    }
    if(message && msg_cap) {
      snprintf(message, msg_cap, "EXTRACT 参数无效或过长");
    }
    return WFM_HLP_ERROR;
  }
  fd = connect_helper_socket();
  if(fd < 0) {
    int e = errno;

    memset(req, 0, req_size);
    free(req);
    if(code && code_cap) {
      snprintf(code, code_cap, "helper_unavailable");
    }
    if(message && msg_cap) {
      snprintf(message, msg_cap, "无法连接 helper socket：%s", strerror(e));
    }
    return WFM_HLP_IO;
  }
  if(ping_helper(fd) != 0) {
    memset(req, 0, req_size);
    free(req);
    close(fd);
    if(code && code_cap) {
      snprintf(code, code_cap, "helper_unavailable");
    }
    if(message && msg_cap) {
      snprintf(message, msg_cap, "helper PING 无有效 PONG");
    }
    return WFM_HLP_IO;
  }
  if(send_frame(fd, msg_type, job_id, req, req_size) != 0) {
    int e = errno;

    memset(req, 0, req_size);
    free(req);
    close(fd);
    if(code && code_cap) {
      snprintf(code, code_cap, "helper_send_failed");
    }
    if(message && msg_cap) {
      snprintf(message, msg_cap, "发送 EXTRACT 失败：%s", strerror(e));
    }
    return WFM_HLP_IO;
  }
  /* 密码只在本缓冲里出现；发送后立即清零再释放。 */
  memset(req, 0, req_size);
  free(req);
  req = NULL;

  payload = (unsigned char *)malloc(WFM_HELPER_MAX_PAYLOAD + 1u);
  if(!payload) {
    close(fd);
    if(code && code_cap) {
      snprintf(code, code_cap, "out_of_memory");
    }
    if(message && msg_cap) {
      snprintf(message, msg_cap, "内存不足（helper 事件缓冲）");
    }
    return WFM_HLP_IO;
  }

  for(;;) {
    int hrc;
    unsigned short type = 0;
    unsigned int psize = 0;
    unsigned long long rid = 0;

    hrc = recv_header_wait(fd, header, job_id, cb, &cancel_sent);
    if(hrc == 0) {
      if(cancel_sent) {
        ret = WFM_HLP_CANCELED;
        if(code && code_cap) {
          snprintf(code, code_cap, "canceled");
        }
      } else {
        ret = WFM_HLP_IO;
        if(code && code_cap) {
          snprintf(code, code_cap, "helper_disconnected");
        }
        if(message && msg_cap) {
          snprintf(message, msg_cap, "helper 断开连接");
        }
      }
      break;
    }
    if(hrc < 0) {
      ret = cancel_sent ? WFM_HLP_CANCELED : WFM_HLP_IO;
      if(code && code_cap) {
        snprintf(code, code_cap, cancel_sent ? "canceled" : "helper_read_failed");
      }
      if(message && msg_cap && !cancel_sent) {
        snprintf(message, msg_cap, "读取 helper 事件失败");
      }
      break;
    }
    if(wfm_frame_decode_header(header, &type, &psize, &rid) != 0 ||
       header[6] != 0 || header[7] != 0) {
      ret = WFM_HLP_IO;
      if(code && code_cap) {
        snprintf(code, code_cap, "protocol_error");
      }
      if(message && msg_cap) {
        snprintf(message, msg_cap, "helper 帧头无效");
      }
      break;
    }
    if(psize > WFM_HELPER_MAX_PAYLOAD) {
      ret = WFM_HLP_IO;
      if(code && code_cap) {
        snprintf(code, code_cap, "protocol_error");
      }
      if(message && msg_cap) {
        snprintf(message, msg_cap, "helper 帧过大");
      }
      break;
    }
    if(recv_exact_timed(fd, payload, psize, 5000) != 0) {
      ret = cancel_sent ? WFM_HLP_CANCELED : WFM_HLP_IO;
      if(code && code_cap) {
        snprintf(code, code_cap, cancel_sent ? "canceled" : "helper_read_failed");
      }
      if(message && msg_cap && !cancel_sent) {
        snprintf(message, msg_cap, "读取 helper 帧内容超时或失败");
      }
      break;
    }
    if(rid != job_id) {
      ret = WFM_HLP_IO;
      if(code && code_cap) {
        snprintf(code, code_cap, "protocol_error");
      }
      if(message && msg_cap) {
        snprintf(message, msg_cap, "helper 响应任务号不匹配");
      }
      break;
    }

    if(type == WFM_MSG_ACCEPTED) {
      continue;
    }
    if(type == WFM_MSG_PROGRESS) {
      uint64_t total;
      uint64_t done;

      if(psize < 16) {
        continue;
      }
      total = ((uint64_t)be32_get(payload) << 32) | be32_get(payload + 4);
      done = ((uint64_t)be32_get(payload + 8) << 32) | be32_get(payload + 12);
      if(total != 0 && done > total) {
        continue;
      }
      if(cb && cb->progress) {
        cb->progress(cb->ctx, (unsigned long long)done,
                     (unsigned long long)total);
      }
      continue;
    }
    if(type == WFM_MSG_CURRENT_FILE) {
      continue; /* 本流程只展示总量进度，不逐文件刷新 */
    }
    if(type == WFM_MSG_PASSWORD_REQUIRED) {
      (void)send_frame(fd, WFM_MSG_ACK_TASK, job_id, NULL, 0);
      ack_sent = 1;
      ret = WFM_HLP_PWD_REQUIRED;
      if(code && code_cap) {
        snprintf(code, code_cap, "archive_password_required");
      }
      if(message && msg_cap) {
        snprintf(message, msg_cap, "压缩包需要密码");
      }
      break;
    }
    if(type == WFM_MSG_DONE) {
      (void)send_frame(fd, WFM_MSG_ACK_TASK, job_id, NULL, 0);
      ack_sent = 1;
      ret = WFM_HLP_OK;
      break;
    }
    if(type == WFM_MSG_ERROR) {
      char ecode[64];
      char emsg[200];

      ecode[0] = 0;
      emsg[0] = 0;
      if(psize >= 8) {
        uint32_t clen = be32_get(payload);
        uint32_t mlen = be32_get(payload + 4);

        if((uint64_t)clen + (uint64_t)mlen <= (uint64_t)psize - 8u) {
          copy_clean(ecode, sizeof(ecode), payload + 8, clen);
          copy_clean(emsg, sizeof(emsg), payload + 8 + clen, mlen);
        }
      }
      if(!ecode[0]) {
        snprintf(ecode, sizeof(ecode), "archive_extract_failed");
      }
      (void)send_frame(fd, WFM_MSG_ACK_TASK, job_id, NULL, 0);
      ack_sent = 1;
      if(code && code_cap) {
        snprintf(code, code_cap, "%s", ecode);
      }
      if(message && msg_cap) {
        snprintf(message, msg_cap, "%s", emsg);
      }
      if(!strcmp(ecode, "archive_password_required")) {
        ret = WFM_HLP_PWD_REQUIRED;
      } else if(!strcmp(ecode, "archive_bad_password")) {
        ret = WFM_HLP_BAD_PWD;
      } else if(!strcmp(ecode, "canceled")) {
        ret = WFM_HLP_CANCELED;
      } else {
        ret = WFM_HLP_ERROR;
      }
      break;
    }
    /* 未知的扩展事件按协议忽略，继续等终态。 */
  }
  (void)ack_sent;
  free(payload);
  close(fd);
  return ret;
}

int
wfm_helper_extract(const char *source, const char *dest_dir,
                   unsigned long long job_id, const char *password,
                   int overwrite, const wfm_extract_cb *cb, char *code,
                   size_t code_cap, char *message, size_t msg_cap) {
  return extract_common(WFM_MSG_EXTRACT, source, dest_dir, job_id, password,
                        overwrite, 0u, NULL, 0, cb, code, code_cap, message,
                        msg_cap);
}

int
wfm_helper_extract_stream(const char *source, const char *dest_dir,
                          unsigned long long job_id, const char *password,
                          int overwrite, unsigned int wait_ms,
                          const unsigned long long *vol_sizes, int vol_count,
                          const wfm_extract_cb *cb, char *code,
                          size_t code_cap, char *message, size_t msg_cap) {
  if(!wait_ms) {
    if(code && code_cap) {
      snprintf(code, code_cap, "invalid_request");
    }
    if(message && msg_cap) {
      snprintf(message, msg_cap, "EXTRACT_STREAM 需要非 0 等待毫秒数");
    }
    return WFM_HLP_ERROR;
  }
  return extract_common(WFM_MSG_EXTRACT_STREAM, source, dest_dir, job_id,
                        password, overwrite, wait_ms, vol_sizes, vol_count,
                        cb, code, code_cap, message, msg_cap);
}

int
wfm_helper_caps(void) {
  unsigned char header[WFM_FRAME_HEADER_SIZE];
  unsigned char pl[8];
  unsigned short type = 0;
  unsigned int psize = 0;
  unsigned long long rid = 0;
  int fd;
  int caps = -1;

  fd = connect_helper_socket();
  if(fd < 0) {
    return -1;
  }
  if(send_frame(fd, WFM_MSG_QUERY_CAPS, 0, NULL, 0) != 0) {
    close(fd);
    return -1;
  }
  if(wait_fd(fd, 0, 1000) != 1 ||
     recv_exact_timed(fd, header, sizeof(header), 1000) != 0) {
    close(fd);
    return -1;
  }
  if(wfm_frame_decode_header(header, &type, &psize, &rid) != 0 ||
     header[6] != 0 || header[7] != 0 || type != WFM_MSG_CAPS || psize != 4u) {
    close(fd);
    return -1;
  }
  if(recv_exact_timed(fd, pl, 4u, 1000) != 0) {
    close(fd);
    return -1;
  }
  caps = (int)be32_get(pl);
  close(fd);
  return caps;
}

#else /* _WIN32: 主机测试只校验线协议纯函数，socket 客户端不编译。 */

int
wfm_helper_probe(void) {
  return -1;
}

const char *
wfm_helper_elf_found(void) {
  return "";
}

int
wfm_helper_ensure(char *err, size_t cap) {
  if(err && cap) {
    snprintf(err, cap, "Windows 主机不支持 Unix socket helper");
  }
  return -1;
}

int
wfm_helper_extract(const char *source, const char *dest_dir,
                   unsigned long long job_id, const char *password,
                   int overwrite, const wfm_extract_cb *cb, char *code,
                   size_t code_cap, char *message, size_t msg_cap) {
  (void)source;
  (void)dest_dir;
  (void)job_id;
  (void)password;
  (void)overwrite;
  (void)cb;
  if(code && code_cap) {
    snprintf(code, code_cap, "unsupported");
  }
  if(message && msg_cap) {
    snprintf(message, msg_cap, "Windows 主机不支持 helper socket");
  }
  return WFM_HLP_IO;
}

int
wfm_helper_caps(void) {
  return -1;
}

int
wfm_helper_extract_stream(const char *source, const char *dest_dir,
                          unsigned long long job_id, const char *password,
                          int overwrite, unsigned int wait_ms,
                          const unsigned long long *vol_sizes, int vol_count,
                          const wfm_extract_cb *cb, char *code,
                          size_t code_cap, char *message, size_t msg_cap) {
  (void)source;
  (void)dest_dir;
  (void)job_id;
  (void)password;
  (void)overwrite;
  (void)wait_ms;
  (void)vol_sizes;
  (void)vol_count;
  (void)cb;
  if(code && code_cap) {
    snprintf(code, code_cap, "unsupported");
  }
  if(message && msg_cap) {
    snprintf(message, msg_cap, "Windows 主机不支持 helper socket");
  }
  return WFM_HLP_IO;
}

#endif

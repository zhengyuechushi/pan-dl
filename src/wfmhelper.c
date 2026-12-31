#include "wfmhelper.h"
#include "boot.h"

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

/* 0.27.0：不再扫描 /data 下其它 helper 路径，只用构建时内嵌的镜像
 * （见 release_embedded_helper）。选中的路径记录在 g_found_elf 供调用方写日志。 */
static char g_found_elf[1024];

const char *
wfm_helper_elf_found(void) {
  return g_found_elf;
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

  /* 0.27.0：只用内嵌 helper（release_embedded_helper 写到固定路径并记录在
   * found）；不再查找 /data/wfm 等其它路径上的 helper ELF。 */
  if(release_embedded_helper(found, sizeof(found), err, cap) != 0) {
    if(!err || !err[0]) {
      set_err(err, cap, "本构建未内嵌 wfm-7zip-helper.elf");
    }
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

/* 0.27.0：构建时是否内嵌了 helper 镜像（空桩构建返回 0）。 */
static int
embedded_helper_present(void) {
  unsigned long csize = 0;
  const unsigned char *img = pan_dl_helper_image(&csize);
  unsigned long rsize = pan_dl_helper_raw_size();

  return img && csize > 0 && rsize > 0 &&
         (unsigned long long)rsize <= 128ULL * 1024ULL * 1024ULL;
}

/* 0.28.1：本进程是否已经用内嵌镜像替换过一次 helper，以及是否已提示过
 * 内嵌镜像过期。内嵌 helper 自身不带 0.28 能力位（embed/ 里的 ELF 忘记
 * 重编）时，若每次 ensure 都重发 ELF，新进程会按同名规则反复终止旧进程：
 * 正在流式解压的连接被断开（helper_disconnected），解压临时文件
 * .wfm-part-* 留在输出目录里，任务退回整包解压/反复预检。所以只替换一次，
 * 之后接受当前 helper（旧版能力仍可流式，只是没有不超时/断连取消）。 */
static int g_replace_tried;
static int g_replace_warned;

/* socket 文件身份（dev+ino）：helper 启动时 unlink 旧 socket 再 bind 新的，
 * 接管成功后 inode 会变化，用来判断新进程是否已经真正接手。 */
static int
helper_socket_identity(unsigned long long *dev, unsigned long long *ino) {
  struct stat st;

  if(!dev || !ino || stat(helper_socket_path(), &st) != 0) {
    return 0;
  }
  *dev = (unsigned long long)st.st_dev;
  *ino = (unsigned long long)st.st_ino;
  return 1;
}

/* 0.27.0：只认内嵌 helper，不再扫描其它 helper 路径；0.28.0 起能力位要求
 * 同时带等卷与断连取消（0.25–0.27 的旧内嵌 helper 也会被替换）。
 * - 没有 helper 在跑：释放并加载内嵌镜像；
 * - 已有 helper 在跑且带全部流式能力位（0.28.0+ 内嵌版）：直接复用；
 * - 已有 helper 在跑但能力位不全（原版/旧版/0.25–0.27 版）：释放并加载内嵌镜像，
 *   新进程启动时会按同名规则终止旧进程并接管 socket；若替换失败但旧
 *   helper 仍能应答（PING 正常），退回继续用它，避免整个解压不可用。
 * 0.28.1：替换/拉起后必须等新进程真正接管 socket（inode 变化且 PING 通）
 * 才返回；只等 PING 会被尚未被终止的旧进程应答，随后新进程杀旧进程，刚
 * 建立的流式解压连接就被断开。且整进程最多替换一次（见 g_replace_tried）。 */
int
wfm_helper_ensure(char *err, size_t cap) {
  int prc;
  int i;
  int rc = -1;
  int caps;
  int had_old;
  unsigned long long old_dev = 0;
  unsigned long long old_ino = 0;

  if(err && cap) {
    err[0] = 0;
  }
  g_found_elf[0] = 0;
  pthread_mutex_lock(&g_launch_lock);
  prc = helper_probe_raw();
  if(prc == 0) {
    caps = wfm_helper_caps();
    if(caps >= 0 &&
       (((unsigned int)caps & WFM_HLP_CAP_STREAM_REQUIRED) ==
        WFM_HLP_CAP_STREAM_REQUIRED)) {
      rc = 0;
      goto out;
    }
    if(!embedded_helper_present()) {
      rc = 0;
      goto out;
    }
    if(g_replace_tried) {
      /* 已经替换过一次，能力位仍不全：内嵌镜像本身就是旧版。再发一次只会
       * 再杀一次可能正在解压的 helper，接受现状。 */
      if(!g_replace_warned) {
        g_replace_warned = 1;
        boot_trace("wfm-helper 警告：内嵌镜像能力位 caps=0x%x 缺少 0.28 流式能力"
                   "（embed/wfm-7zip-helper.elf 可能未重编），沿用当前 helper "
                   "不再替换；暂停保持等待/断连取消需重编内嵌 helper",
                   caps);
      }
      rc = 0;
      goto out;
    }
    /* 现有 helper 不支持 0.28.0 流式等卷/断连取消（原版/旧版）：用内嵌 helper 替换。 */
    boot_trace("wfm-helper：运行中的 helper 能力位 caps=0x%x 缺少 0.28 流式能力，"
               "发送内嵌镜像替换（等待新进程接管 socket）", caps);
  } else if(prc == -2) {
    set_err(err, cap,
            "helper socket 已连上但无有效 PONG，保留现有进程不重启");
    goto out;
  }
  had_old = (prc == 0) && helper_socket_identity(&old_dev, &old_ino);
  g_replace_tried = 1;
  if(send_helper_elf(err, cap) != 0) {
    if(prc == 0) {
      /* 替换失败但原来的 helper 仍能 PING：回退复用它。 */
      rc = 0;
    }
    goto out;
  }
  for(i = 0; i < 60; i++) {
    unsigned long long dev = 0;
    unsigned long long ino = 0;

    usleep(100000);
    /* 旧进程还占着原 socket：新进程尚未接管，继续等（此时 PING 会被旧进程
     * 应答，提前返回就会踩到上面注释里的断开问题）。 */
    if(had_old && helper_socket_identity(&dev, &ino) &&
       dev == old_dev && ino == old_ino) {
      continue;
    }
    prc = helper_probe_raw();
    if(prc == 0) {
      int ncaps = wfm_helper_caps();

      if(ncaps >= 0 &&
         (((unsigned int)ncaps & WFM_HLP_CAP_STREAM_REQUIRED) ==
          WFM_HLP_CAP_STREAM_REQUIRED)) {
        boot_trace("wfm-helper：内嵌镜像已接管 socket（caps=0x%x）", ncaps);
      } else if(!g_replace_warned) {
        g_replace_warned = 1;
        boot_trace("wfm-helper 警告：刚拉起的内嵌镜像能力位 caps=0x%x 仍缺少 "
                   "0.28 流式能力（embed/wfm-7zip-helper.elf 未重编？），"
                   "继续使用但暂停保持等待/断连取消不生效",
                   ncaps >= 0 ? ncaps : 0);
      }
      rc = 0;
      goto out;
    }
    /* prc == -2：socket 已换新但进程还没开始应答（启动中），继续等到超时。 */
  }
  prc = helper_probe_raw();
  if(prc == 0) {
    /* 新进程没接管成功，但旧 helper 仍能响应：先用着，避免整个解压不可用。 */
    boot_trace("wfm-helper 警告：发送内嵌镜像 6 秒内未接管 socket，继续使用"
               "原 helper");
    rc = 0;
    goto out;
  }
  if(prc == -2) {
    set_err(err, cap, "helper 已启动但 PING 无有效 PONG");
  } else {
    set_err(err, cap, "helper ELF 已发送但 6 秒内未就绪");
  }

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

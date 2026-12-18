/* The Baidu Netdisk client.
 *
 * Same three jobs as quark.c - hold a session, list a directory, mint a
 * download link - because those are the three things a download queue needs
 * from any drive. What differs is every wire detail, and the differences are
 * the reason this is its own file rather than a branch inside quark.c:
 *
 *   - the session is a BDUSS cookie, and the listing and the download want
 *     *opposite* User-Agents (see BD_API_UA / BD_DL_UA in baidu.h);
 *   - a file is addressed by path, not by a short id;
 *   - paging is offset/limit, not page number;
 *   - some failures are account-level and must never be retried.
 *
 * The endpoint shapes come from OpenList's drivers/baidu_netdisk (the AList
 * successor) and were cross-checked against BaiduPCS-Go, which is the one
 * implementation known to reach the official client's speed on an SVIP
 * account. Neither is documentation, so every failure keeps the raw body: a
 * guessed field name should show up as the actual bytes, not as "no files". */

#include "baidu.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "boot.h"
#include "bdqrb.h"
#include "cookie.h"
#include "httpc.h"
#include "json.h"

#define BD_HOST "https://pan.baidu.com"
#define BD_RAW_MAX 600

static char g_data[512];
static char g_raw[BD_RAW_MAX + 1];
static char g_err[320];

/* Every business call goes through one shared request buffer that is not
 * re-entrant, so the calls are serialised. The API handlers already run one at
 * a time; the queue's worker threads do not, and each of them mints its own
 * link at start. */
static pthread_mutex_t g_call_lock = PTHREAD_MUTEX_INITIALIZER;

/* ------------------------------------------------------------- utilities */

const char *
bd_last_raw(void) {
  return g_raw;
}

const char *
bd_last_error(void) {
  return g_err;
}

/* Keeps the head of a response so a failure can quote what actually arrived. */
static void
keep_raw(const char *body, size_t len) {
  size_t n = len < BD_RAW_MAX ? len : BD_RAW_MAX;

  if(!body) {
    g_raw[0] = 0;
    return;
  }
  memcpy(g_raw, body, n);
  g_raw[n] = 0;
  for(n = 0; g_raw[n]; n++) {
    if(g_raw[n] == '\r' || g_raw[n] == '\n' || g_raw[n] == '\t') {
      g_raw[n] = ' ';
    }
  }
}

/* Copies at most `max` bytes of src without splitting a UTF-8 sequence. The
 * message a refusal carries is Chinese, and cutting it mid-character puts a
 * replacement glyph exactly where the reason was. */
static void
clip_utf8(char *out, size_t cap, const char *src, size_t max) {
  size_t i = 0;
  size_t keep = 0;

  if(cap == 0) {
    return;
  }
  out[0] = 0;
  if(!src) {
    return;
  }
  while(src[i] && i < max) {
    unsigned char c = (unsigned char)src[i];
    size_t len = c < 0x80 ? 1
                 : (c >> 5) == 0x6 ? 2
                 : (c >> 4) == 0xE ? 3
                 : (c >> 3) == 0x1E ? 4
                                    : 1;

    if(i + len > max || i + len >= cap) {
      break;
    }
    i += len;
    keep = i;
  }
  memcpy(out, src, keep);
  out[keep] = 0;
}

/* A growable body buffer. A listing of a thousand entries runs past a hundred
 * kilobytes, so this cannot live on a worker thread's stack. */
typedef struct {
  char *p;
  size_t len;
  size_t cap;
  int oom;
} body_buf;

static int
body_write(void *ctx, const void *data, size_t len) {
  body_buf *b = (body_buf *)ctx;
  size_t need;

  if(b->oom) {
    return -1;
  }
  need = b->len + len + 1;
  if(need > b->cap) {
    size_t want = b->cap ? b->cap : 4096;
    char *np;

    while(want < need) {
      want *= 2;
    }
    if(want > 8u * 1024u * 1024u) {
      b->oom = 1;
      return -1;
    }
    np = (char *)realloc(b->p, want);
    if(!np) {
      b->oom = 1;
      return -1;
    }
    b->p = np;
    b->cap = want;
  }
  memcpy(b->p + b->len, data, len);
  b->len += len;
  b->p[b->len] = 0;
  return 0;
}

/* Percent-encodes into `out`. `keep_slash` leaves '/' literal, which keeps a
 * path query readable in a log and stays inside RFC 3986 either way. */
static int
url_enc(const char *s, char *out, size_t cap, int keep_slash) {
  static const char hex[] = "0123456789ABCDEF";
  size_t o = 0;

  if(!out || cap == 0) {
    return -1;
  }
  out[0] = 0;
  for(; s && *s; s++) {
    unsigned char c = (unsigned char)*s;
    int plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
                c == '~' || (keep_slash && c == '/');

    if(plain) {
      if(o + 2 > cap) {
        return -1;
      }
      out[o++] = (char)c;
    } else {
      if(o + 4 > cap) {
        return -1;
      }
      out[o++] = '%';
      out[o++] = hex[c >> 4];
      out[o++] = hex[c & 0x0f];
    }
  }
  out[o] = 0;
  return (int)o;
}

/* Joins a directory and a name into one path, skipping the double slash that a
 * naive join produces at the root ("/" + "/x"). */
static void
path_join(const char *dir, const char *name, char *out, size_t cap) {
  size_t len;

  if(!dir || !dir[0] || !strcmp(dir, "/")) {
    snprintf(out, cap, "/%s", name ? name : "");
    return;
  }
  snprintf(out, cap, "%s", dir);
  len = strlen(out);
  if(len + 1 < cap && out[len - 1] != '/') {
    out[len] = '/';
    out[len + 1] = 0;
  }
  len = strlen(out);
  if(len + 1 < cap) {
    snprintf(out + len, cap - len, "%s", name ? name : "");
  }
}

/* The name part of a path. The listing normally carries server_filename, but
 * the path is what the download needs and the two must not drift apart: when
 * only one of them arrives, the other is derived from it rather than left
 * empty and failing later with "参数错误". */
static const char *
path_name(const char *path) {
  const char *slash = strrchr(path ? path : "", '/');

  return slash && slash[1] ? slash + 1 : (path ? path : "");
}

/* ---------------------------------------------------------------- session */

int
bd_init(const char *data_dir) {
  snprintf(g_data, sizeof(g_data), "%.500s", data_dir ? data_dir : ".");
  return 0;
}

/* Two files, and neither of them is called cookie.txt.
 *
 * That name already belongs to the quark session, and a shared one would be the
 * worst kind of bug: a quark cookie pasted into the baidu pane would be read
 * back as a valid session, pass the "is it non-empty" check, and fail every
 * request with a 403 that says nothing. Separate names make the two logins
 * impossible to confuse on disk. */
static void
session_path(char *out, size_t cap) {
  snprintf(out, cap, "%.480s/baidu-cookie.txt", g_data);
}

static void
account_path(char *out, size_t cap) {
  snprintf(out, cap, "%.480s/baidu-account.txt", g_data);
}

int
bd_load(bd_session *s) {
  char path[600];
  FILE *f;
  size_t n;

  memset(s, 0, sizeof(*s));
  session_path(path, sizeof(path));
  f = fopen(path, "rb");
  if(!f) {
    return 0;
  }
  n = fread(s->cookie, 1, sizeof(s->cookie) - 1, f);
  fclose(f);
  s->cookie[n] = 0;
  while(n && (s->cookie[n - 1] == '\n' || s->cookie[n - 1] == '\r')) {
    s->cookie[--n] = 0;
  }
  s->valid = n > 0;

  account_path(path, sizeof(path));
  f = fopen(path, "rb");
  if(f) {
    char line[160];

    if(fgets(line, sizeof(line), f)) {
      line[strcspn(line, "\r\n")] = 0;
      snprintf(s->nickname, sizeof(s->nickname), "%.60s", line);
    }
    if(fgets(line, sizeof(line), f)) {
      long long total = 0;
      long long used = 0;

      if(sscanf(line, "%lld %lld", &total, &used) == 2) {
        s->total_bytes = total;
        s->used_bytes = used;
      }
    }
    fclose(f);
  }
  return 0;
}

int
bd_save(const bd_session *s) {
  char path[600];
  FILE *f;

  session_path(path, sizeof(path));
  f = fopen(path, "w");
  if(!f) {
    return -1;
  }
  /* 0600 from the first byte: the directory is reachable over FTP and a
   * BDUSS is a whole-account credential, not a netdisk-only token. */
  fchmod(fileno(f), 0600);
  fwrite(s->cookie, 1, strlen(s->cookie), f);
  fclose(f);
  chmod(path, 0600);

  account_path(path, sizeof(path));
  f = fopen(path, "w");
  if(f) {
    fchmod(fileno(f), 0600);
    if(s->nickname[0]) {
      fprintf(f, "%s\n", s->nickname);
    } else {
      fprintf(f, "\n");
    }
    fprintf(f, "%lld %lld\n", s->total_bytes, s->used_bytes);
    fclose(f);
    chmod(path, 0600);
  }
  return 0;
}

void
bd_logout(void) {
  char path[600];

  bd_qr_bg_stop();
  session_path(path, sizeof(path));
  unlink(path);
  account_path(path, sizeof(path));
  unlink(path);
}

/* ---------------------------------------------------------- cookie import */

int
bd_set_cookie(const char *raw, bd_session *s, char *err, size_t cap) {
  char clean[BD_COOKIE_MAX];
  int n;

  if(!raw) {
    snprintf(err, cap, "内容为空");
    return -1;
  }
  n = cookie_extract(raw, clean, sizeof(clean));
  if(n == 0) {
    snprintf(err, cap,
             "这段内容里没有 cookie。它应该长这样：BDUSS=xxx; STOKEN=yyy。"
             "若开发者工具显示「Provisional headers are shown」，说明那条请求"
             "没真正发出，换一条状态 200 的再复制。");
    return -1;
  }
  /* A session without BDUSS is not a baidu session. This is the check that
   * catches a quark cookie pasted into the wrong pane - it would otherwise be
   * stored happily and fail every request with a 403 about nothing. */
  if(!strstr(clean, "BDUSS=")) {
    /* Name what was recognised. "No BDUSS" alone is the sentence that had a
     * user staring at a paste that plainly contained BDUSS, unable to say
     * which of four parsers had gone wrong. */
    char keys[300];
    int nk = 0;

    bd_cookie_keys(clean, keys, sizeof(keys), &nk);
    snprintf(err, cap,
             "这段里没有 BDUSS，不是百度网盘的登录态。认出了 %d 个字段：%.200s。"
             "百度那边至少要有 BDUSS（通常还有 STOKEN）。",
             nk, nk ? keys : "（一个都没有）");
    return -1;
  }
  if(n < 16) {
    snprintf(err, cap, "cookie 太短了（%d 字节），BDUSS 本身就有几百个字符",
             n);
    return -1;
  }
  memset(s, 0, sizeof(*s));
  snprintf(s->cookie, sizeof(s->cookie), "%.6800s", clean);
  s->valid = 1;
  s->verified = 0;
  /* A scan that is still waiting would otherwise land on top of this paste a
   * minute later and silently swap the account back. The paste is the newer
   * instruction, so it cancels the scan. */
  bd_qr_bg_stop();
  return 0;
}

int
bd_cookie_keys(const char *cookie, char *out, size_t cap, int *count) {
  const char *p = cookie;
  size_t o = 0;
  int n = 0;

  if(out && cap) {
    out[0] = 0;
  }
  if(count) {
    *count = 0;
  }
  if(!cookie) {
    return 0;
  }
  while(*p) {
    const char *name = p;
    size_t len;

    while(*p && *p != '=' && *p != ';') {
      p++;
    }
    len = (size_t)(p - name);
    while(len && (*name == ' ' || *name == '\t')) {
      name++;
      len--;
    }
    if(len) {
      n++;
      /* Names only. A cookie value is a credential and this string is shown. */
      if(out && o + len + 2 < cap) {
        if(o) {
          out[o++] = ',';
        }
        memcpy(out + o, name, len);
        o += len;
        out[o] = 0;
      }
    }
    while(*p && *p != ';') {
      p++;
    }
    if(*p == ';') {
      p++;
    }
  }
  if(count) {
    *count = n;
  }
  return n;
}

/* -------------------------------------------------------------- transport */

static int
fetch_n(const char *url, const char *cookie, const char *ua, char **out,
        size_t *outlen, http_result *meta, int read_ms, char *err,
        size_t errcap) {
  http_req req;
  body_buf buf;
  char *hdr = NULL;
  int rc;

  memset(&req, 0, sizeof(req));
  memset(&buf, 0, sizeof(buf));
  memset(meta, 0, sizeof(*meta));
  if(out) {
    *out = NULL;
  }
  if(outlen) {
    *outlen = 0;
  }

  /* Heap, not stack: the header is a few kilobytes of credential on a worker
   * thread whose stack is not ours to gamble with. */
  {
    size_t need = (cookie ? strlen(cookie) : 0) + 220;

    hdr = (char *)malloc(need);
    if(!hdr) {
      snprintf(err, errcap, "内存不足");
      return -1;
    }
    snprintf(hdr, need,
             "Cookie: %.6800s\r\n"
             "Accept: application/json, text/plain, */*\r\n"
             "Accept-Language: zh-CN,zh;q=0.9\r\n"
             "Referer: https://pan.baidu.com/disk/home\r\n"
             "Origin: https://pan.baidu.com\r\n",
             cookie ? cookie : "");
  }

  req.url = url;
  req.method = "GET";
  req.extra_headers = hdr;
  req.user_agent = ua;
  req.timeout_ms = 25000;
  req.read_ms = read_ms;
  /* Without these two the body goes nowhere and every call looks like an
   * account with no files. */
  req.write = body_write;
  req.write_ctx = &buf;

  rc = http_perform(&req, meta);
  free(hdr);
  if(rc != 0) {
    free(buf.p);
    snprintf(err, errcap, "%.200s", meta->err[0] ? meta->err : "请求失败");
    return -1;
  }
  if(out) {
    *out = buf.p;
    if(outlen) {
      *outlen = buf.len;
    }
  } else {
    free(buf.p);
  }
  return 0;
}

/* The text-only callers keep their old signature: a body that is parsed as
 * JSON never needs its length, and it is already NUL-terminated. */
static int
fetch(const char *url, const char *cookie, const char *ua, char **out,
      http_result *meta, char *err, size_t errcap) {
  return fetch_n(url, cookie, ua, out, NULL, meta, 0, err, errcap);
}

/* ---------------------------------------------------------------- request */

/* Runs one GET against the API host and leaves the parsed body in *out.
 *
 * `path` starts with '/' and may carry a query string. The answer is checked
 * for a business-level failure before the caller ever sees it, because baidu
 * reports "not logged in" and "blacklisted" as errno fields inside a 200
 * response - the HTTP status alone would call those successes. */
static int
bd_call_locked(const bd_session *s, const char *path, json_value **out,
               char *err, size_t errcap) {
  char url[2048];
  http_result meta;
  char *body = NULL;
  json_value *root;
  char jerr[120];
  char *q;
  long long code;

  if(out) {
    *out = NULL;
  }
  if(!s || !s->valid || !s->cookie[0]) {
    snprintf(err, errcap, "还没有登录百度账号，先粘贴 cookie 或扫码");
    return -1;
  }
  if(!path || path[0] != '/') {
    snprintf(err, errcap, "接口路径必须以 / 开头");
    return -1;
  }
  snprintf(url, sizeof(url), "%s%.1600s", BD_HOST, path);
  if(fetch(url, s->cookie, BD_API_UA, &body, &meta, err, errcap)) {
    keep_raw(NULL, 0);
    snprintf(g_err, sizeof(g_err), "%.260s", err);
    free(body);
    return -1;
  }
  keep_raw(body, body ? strlen(body) : 0);
  if(meta.status != 200) {
    /* 403 with an empty body is what a wrong User-Agent looks like, so the
     * status is reported with the body attached even when the body is empty. */
    char why[200];

    clip_utf8(why, sizeof(why), body ? body : "", 170);
    snprintf(g_err, sizeof(g_err), "HTTP %d: %.200s", meta.status,
             body ? body : "");
    snprintf(err, errcap, "HTTP %d（请求被拒）%s%.160s", meta.status,
             why[0] ? "：" : "", why);
    free(body);
    return -1;
  }
  if(!body) {
    snprintf(err, errcap, "服务器返回了空内容");
    return -1;
  }
  q = body;
  while(*q == '\r' || *q == '\n' || *q == ' ' || *q == '\t') {
    q++;
  }
  if((unsigned char)q[0] == 0xef && (unsigned char)q[1] == 0xbb &&
     (unsigned char)q[2] == 0xbf) {
    q += 3;
  }
  if(*q != '{' && *q != '[') {
    snprintf(err, errcap, "返回的不是 JSON：%.120s", q);
    snprintf(g_err, sizeof(g_err), "返回的不是 JSON：%.240s", q);
    free(body);
    return -1;
  }
  root = json_parse(q, jerr, sizeof(jerr));
  free(body);
  if(!root) {
    snprintf(err, errcap, "JSON 解析失败：%.80s", jerr);
    return -1;
  }

  code = json_int(json_get(root, "errno"), 0);
  if(code == 0) {
    code = json_int(json_get(root, "error_code"), 0);
  }
  if(code != 0) {
    const char *msg = json_str(json_get(root, "errmsg"), NULL);
    /* Copied out before the tree is freed: json_str points into it, and the
     * refusal text is the only statement of *why* the service said no. */
    char why[200];

    if(!msg || !msg[0]) {
      msg = json_str(json_get(root, "error_msg"), NULL);
    }
    clip_utf8(why, sizeof(why), msg ? msg : "", 150);
    json_free(root);
    if(code == BD_CODE_BLACKLIST_A || code == BD_CODE_BLACKLIST_B) {
      /* Not a transient failure. Retrying is what deepens the mark, so the
       * sentence the user gets says stop rather than try again. */
      snprintf(err, errcap,
               "百度把这次请求判成了第三方客户端（%lld），账号可能已被限速。"
               "不要再重试，先换网络或等几小时；继续重试只会加重标记。",
               code);
      snprintf(g_err, sizeof(g_err), "%.280s", err);
      return -1;
    }
    if(code == BD_CODE_NEED_LOGIN || code == BD_CODE_PCS_NEED_LOGIN ||
       code == BD_CODE_XPAN_NO_SESSION || code == BD_CODE_XPAN_NEED_LOGIN ||
       code == 20017) {
      snprintf(err, errcap, "百度登录已失效（%lld），请重新扫码或粘贴 cookie",
               code);
      snprintf(g_err, sizeof(g_err), "%.280s", err);
      return -1;
    }
    if(code == 31023 || code == 2) {
      snprintf(err, errcap, "百度说参数不对（%lld）：%.120s", code,
               why[0] ? why : "没有给出原因");
      snprintf(g_err, sizeof(g_err), "%.280s", err);
      return -1;
    }
    snprintf(err, errcap, "百度返回错误 %lld：%.120s", code,
             why[0] ? why : "没有给出原因");
    snprintf(g_err, sizeof(g_err), "%.280s", err);
    return -1;
  }
  *out = root;
  return 0;
}

/* Everything below goes through this one entry point, and it is the only place
 * that takes the lock.
 *
 * httpc is not re-entrant - its request scratch buffers are shared - and two
 * threads now reach it: the API thread listing a folder, and a download worker
 * minting a link the moment its file starts. quark.c solves the same problem
 * the same way; putting the lock here rather than around the callers is what
 * makes it impossible to add a third caller that forgets. */
static int
bd_call(const bd_session *s, const char *path, json_value **out, char *err,
        size_t errcap) {
  int rc;

  pthread_mutex_lock(&g_call_lock);
  rc = bd_call_locked(s, path, out, err, errcap);
  pthread_mutex_unlock(&g_call_lock);
  return rc;
}

/* ------------------------------------------------------------ scan login */

/* passport.baidu.com answers a non-browser User-Agent with a login wall rather
 * than an error, so the scan endpoints get a real browser UA. BD_API_UA is a
 * literal host string that the netdisk API compares - it means nothing here. */
#define BD_PASSPORT "https://passport.baidu.com"
#define BD_WEB_UA \
  "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 " \
  "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36"

/* The scan endpoints want a device id shaped like a UUID. Its value does not
 * matter (nothing here logs one back in), only that all four segments carry the
 * version/variant nibbles the service expects. */
static void
bd_gid(char *out, size_t cap) {
  unsigned long long t = (unsigned long long)time(NULL);

  snprintf(out, cap, "%08x-%04x-4%03x-a%03x-%012llx", (unsigned)(t & 0xffffffff),
           (unsigned)((t >> 8) & 0xffff), (unsigned)((t >> 4) & 0xfff),
           (unsigned)((t >> 2) & 0xfff), t & 0xffffffffffffULL);
}

/* The channel is keyed by the sign, and the gid is what makes the two calls
 * look like one device asking about it. Minting a fresh one per request told
 * the service "a different console is polling this channel" twice a second;
 * it is kept for the life of the process instead, next to the sign it belongs
 * to. */
static char g_qr_gid[64];

/* The scan's own cookie jar. getqrcode sets BAIDUID on passport.baidu.com, and
 * the exchange at the end of the flow only hands out a session to a caller that
 * comes back with it - a request from a "different browser" is answered with a
 * login page instead of credentials. One mutex guards this jar and the waiter's
 * state below, because a new scan starts on a request thread while the previous
 * waiter may still be inside a poll. */
static pthread_mutex_t g_qr_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_qr_jar[BD_COOKIE_MAX];

/* The envelope the waiter last saw. Written by the waiter thread, read by the
 * request thread, so it has its own lock: g_qr_lock is held across jar writes
 * and publishing, and nesting the two would be one deadlock away from a console
 * that stops answering after a scan. */
static pthread_mutex_t g_probe_lock = PTHREAD_MUTEX_INITIALIZER;
static bd_qr_probe g_probe;
static time_t g_probe_t0;

static void
probe_reset(void) {
  pthread_mutex_lock(&g_probe_lock);
  memset(&g_probe, 0, sizeof(g_probe));
  g_probe.last_errno = -1;
  g_probe.last_status = -1;
  g_probe_t0 = time(NULL);
  pthread_mutex_unlock(&g_probe_lock);
}

static void
probe_poll(void) {
  pthread_mutex_lock(&g_probe_lock);
  g_probe.polls++;
  pthread_mutex_unlock(&g_probe_lock);
}

static void
probe_errno(int val) {
  pthread_mutex_lock(&g_probe_lock);
  g_probe.last_errno = val;
  pthread_mutex_unlock(&g_probe_lock);
}

static void
probe_status(int st, int has_ticket) {
  pthread_mutex_lock(&g_probe_lock);
  g_probe.last_status = st;
  if(has_ticket) {
    g_probe.saw_ticket = 1;
  }
  pthread_mutex_unlock(&g_probe_lock);
}

static void
probe_exchange(int http) {
  pthread_mutex_lock(&g_probe_lock);
  g_probe.exchanged = 1;
  g_probe.exchange_http = http;
  pthread_mutex_unlock(&g_probe_lock);
}

void
bd_qr_probe_get(bd_qr_probe *p) {
  if(!p) {
    return;
  }
  pthread_mutex_lock(&g_probe_lock);
  *p = g_probe;
  if(g_probe_t0) {
    p->elapsed_s = (long long)(time(NULL) - g_probe_t0);
  }
  pthread_mutex_unlock(&g_probe_lock);
}

static const char *
bd_qr_gid(void) {
  if(!g_qr_gid[0]) {
    bd_gid(g_qr_gid, sizeof(g_qr_gid));
  }
  return g_qr_gid;
}

/* How long one wait may last before the caller gives up and asks again. The
 * endpoint is a long poll: untouched, it holds for about thirty seconds and
 * then answers {"errno":1}. Asking for a shorter answer only costs one extra
 * request per window and keeps us clear of the thirty-second edge - a server
 * that answers at 30.2 s would otherwise always be cut off.
 *
 * Untouched also means this call blocks, which is why it no longer runs on a
 * request thread (see bd_qr_bg_start).
 *
 * Eight seconds: the waiter has its own thread now, so the only thing a short
 * window buys is a faster reaction to a scan that was replaced - which the gen
 * counter already handles - while the cost is real. Every abort throws away a
 * request that was sitting on the channel at the exact moment the phone might
 * have confirmed, and the console's window then shows a client that keeps
 * vanishing mid-answer. A browser holds the same request for the full thirty
 * seconds; eight keeps that shape without ever racing the thirty-second edge. */
#define BD_QR_POLL_READ_MS 8000

/* Percent-decodes in place into `out`. '+' is deliberately left alone: BDUSS is
 * base64, so a literal '+' is part of the credential and turning it into a
 * space would corrupt a session that the service just handed out. */
static void
bd_url_dec(const char *in, char *out, size_t cap) {
  size_t o = 0;

  if(!out || cap == 0) {
    return;
  }
  out[0] = 0;
  for(; in && *in && o + 1 < cap; in++) {
    if(*in == '%' && in[1] && in[2]) {
      int hi = in[1] >= '0' && in[1] <= '9' ? in[1] - '0'
               : in[1] >= 'a' && in[1] <= 'f' ? in[1] - 'a' + 10
               : in[1] >= 'A' && in[1] <= 'F' ? in[1] - 'A' + 10
                                              : -1;
      int lo = in[2] >= '0' && in[2] <= '9' ? in[2] - '0'
               : in[2] >= 'a' && in[2] <= 'f' ? in[2] - 'a' + 10
               : in[2] >= 'A' && in[2] <= 'F' ? in[2] - 'A' + 10
                                              : -1;

      if(hi >= 0 && lo >= 0) {
        out[o++] = (char)((hi << 4) | lo);
        in += 2;
        continue;
      }
    }
    out[o++] = *in;
  }
  out[o] = 0;
}

/* The QR image, fetched by the console rather than by the browser.
 *
 * Putting the passport URL straight into <img src> was the first attempt, and
 * it failed on the console: the page's browser could not load it while the ELF
 * reached the same host without any trouble. Different TLS stack, empty cookie
 * jar, and no way to ask either of them why. One proxied request removes the
 * whole class, and costs a static buffer. */
#define BD_QR_PNG_MAX (64 * 1024)
static char g_png[BD_QR_PNG_MAX];
static size_t g_png_len;
static char g_png_type[40];

static int
bd_qr_image(const char *imgurl, char *err, size_t errcap) {
  char *body = NULL;
  size_t len = 0;
  http_result meta;
  const char *type = "image/png";

  g_png_len = 0;
  g_png_type[0] = 0;
  if(fetch_n(imgurl, NULL, BD_WEB_UA, &body, &len, &meta, 0, err, errcap)) {
    return -1;
  }
  if(meta.status != 200) {
    snprintf(err, errcap, "二维码图片没取到：HTTP %d", meta.status);
    free(body);
    return -1;
  }
  if(!body || len < 64) {
    snprintf(err, errcap, "二维码图片是空的（%d 字节）", (int)len);
    free(body);
    return -1;
  }
  if(len > sizeof(g_png)) {
    snprintf(err, errcap, "二维码图片太大（%d 字节）", (int)len);
    free(body);
    return -1;
  }
  /* PNG and JPEG have both been served at different times, so sniff rather than
   * pin one. Anything else is refused: an HTML login wall forwarded as an image
   * shows up in the browser as a broken picture and says nothing. */
  if((unsigned char)body[0] == 0x89 && body[1] == 'P') {
    type = "image/png";
  } else if((unsigned char)body[0] == 0xff && (unsigned char)body[1] == 0xd8) {
    type = "image/jpeg";
  } else if(!strncmp(body, "GIF8", 4)) {
    type = "image/gif";
  } else {
    keep_raw(body, len < BD_RAW_MAX ? len : BD_RAW_MAX);
    snprintf(err, errcap, "百度返回的不是图片：%.80s", body);
    free(body);
    return -1;
  }
  memcpy(g_png, body, len);
  g_png_len = len;
  snprintf(g_png_type, sizeof(g_png_type), "%s", type);
  free(body);
  boot_trace("百度扫码：二维码图 %d 字节 %s", (int)g_png_len, g_png_type);
  return 0;
}

const char *
bd_qr_png(size_t *len) {
  if(len) {
    *len = g_png_len;
  }
  return g_png_len ? g_png : NULL;
}

const char *
bd_qr_png_type(void) {
  return g_png_type[0] ? g_png_type : "image/png";
}

int
bd_qr_new(char *imgurl, size_t urlcap, char *sign, size_t signcap, char *err,
          size_t errcap) {
  char url[900];
  char jerr[120];
  char *body = NULL;
  http_result meta;
  json_value *v;
  const char *img;
  const char *sg;
  long long tt = (long long)time(NULL) * 1000;
  long long code;

  if(!imgurl || urlcap < 8 || !sign || signcap < 8) {
    snprintf(err, errcap, "内部参数错误");
    return -1;
  }
  imgurl[0] = 0;
  sign[0] = 0;
  snprintf(url, sizeof(url),
           BD_PASSPORT "/v2/api/getqrcode?lp=pc&qrloginfrom=pc&gid=%s"
           "&callback=&apiver=v3&tt=%lld&_=%lld",
           bd_qr_gid(), tt, tt);
  boot_trace("百度扫码：取二维码");
  if(fetch(url, NULL, BD_WEB_UA, &body, &meta, err, errcap)) {
    return -1;
  }
  v = json_parse(body, jerr, sizeof(jerr));
  free(body);
  if(!v) {
    snprintf(err, errcap, "取二维码的返回不是 JSON（HTTP %d）：%.80s", meta.status,
             jerr);
    return -1;
  }
  code = json_int(json_get(v, "errno"), -1);
  img = json_str(json_get(v, "imgurl"), NULL);
  sg = json_str(json_get(v, "sign"), NULL);
  if(code != 0 || !img || !img[0] || !sg || !sg[0]) {
    snprintf(err, errcap, "取二维码失败（errno=%lld %.80s）", code,
             json_str(json_get(v, "errmsg"), ""));
    json_free(v);
    return -1;
  }
  /* Kept for the exchange at the end of the flow. qrbdusslogin only hands out a
   * session to the caller that asked for the code - the BAIDUID set here is how
   * it recognises them, and a request without it gets a login page back. */
  pthread_mutex_lock(&g_qr_lock);
  g_qr_jar[0] = 0;
  cookie_jar_merge(g_qr_jar, sizeof(g_qr_jar), meta.set_cookie);
  pthread_mutex_unlock(&g_qr_lock);
  boot_trace("百度扫码：取码带回 Set-Cookie %d 字节", (int)strlen(meta.set_cookie));
  /* What the live service actually returns here is neither an absolute URL nor
   * a path: imgurl comes back as "passport.baidu.com/v2/api/qrcode?sign=..."
   * with no scheme at all. Handed to <img src> that resolves against the console
   * itself ("http://192.168.x.x:8520/passport.baidu.com/..."), which is exactly
   * the "image failed to load" the first build showed. Three shapes, one rule:
   * never return something a browser would resolve relative to this page. */
  if(!strncmp(img, "https://", 8) || !strncmp(img, "http://", 7)) {
    snprintf(imgurl, urlcap, "%s", img);
  } else if(img[0] == '/') {
    snprintf(imgurl, urlcap, BD_PASSPORT "%s", img);
  } else {
    snprintf(imgurl, urlcap, "https://%s", img);
  }
  snprintf(sign, signcap, "%s", sg);
  json_free(v);
  /* Fetched here, while the sign is still fresh, so the page can show the image
   * immediately and a failure is reported as a failure to start - not as a
   * broken picture on a page that pretends everything is fine. */
  if(bd_qr_image(imgurl, err, errcap)) {
    return -1;
  }
  boot_trace("百度扫码：拿到 sign %d 字节", (int)strlen(sign));
  return 0;
}

/* Step 3 of the scan login, and the one that is easy to miss.
 *
 * The value the channel hands over after the confirm tap is not a BDUSS. It is
 * a one-shot ticket, worth a session only at qrbdusslogin, and only when the
 * call comes back with the cookie jar that asked for the code. Storing the
 * ticket as if it were a BDUSS is the mistake that produces an account which
 * reports "logged in" and then answers -6 to every listing - which is what the
 * first build did: it waited for a status the service never sends, so nothing
 * was ever exchanged at all.
 *
 * The session arrives as Set-Cookie on this response, and the same values also
 * sit in the body under data.session. Both are used: the header is what a
 * browser keeps, the body survives a deployment that stops setting the header.
 * Which one this service honours is settled by asking it who we are, not by
 * guessing. */
static int
qr_exchange(const char *ticket, const char *jar, bd_session *s, char *err,
            size_t errcap) {
  char url[1400];
  char enc[900];
  char pair[700];
  char bduss[600];
  char stoken[200];
  char setc[BD_COOKIE_MAX];
  char cand[2][BD_COOKIE_MAX];
  char note[260];
  char werr[300];
  char *body = NULL;
  size_t blen = 0;
  http_result meta;
  long long tt = (long long)time(NULL) * 1000;
  int i;

  bduss[0] = 0;
  stoken[0] = 0;
  setc[0] = 0;
  note[0] = 0;
  werr[0] = 0;
  cand[0][0] = 0;
  cand[1][0] = 0;
  for(i = 0; i < 2 && !bduss[0]; i++) {
    /* Appended the way the browser appends it - as it came back from the
     * channel. A ticket that turns up percent-encoded is retried decoded,
     * because both forms are in circulation and the service accepts one. */
    if(i == 0) {
      snprintf(enc, sizeof(enc), "%s", ticket);
    } else {
      bd_url_dec(ticket, enc, sizeof(enc));
    }
    snprintf(url, sizeof(url),
             BD_PASSPORT "/v3/login/main/qrbdusslogin?bduss=%s"
             "&u=https%%3A%%2F%%2Fpan.baidu.com%%2Fdisk%%2Fhome"
             "&loginVersion=v4&qrcode=1&tpl=netdisk&apiver=v3"
             "&tt=%lld&v=%lld&traceid=&callback=",
             enc, tt, tt);
    free(body);
    body = NULL;
    blen = 0;
    memset(&meta, 0, sizeof(meta));
    if(fetch_n(url, jar && jar[0] ? jar : NULL, BD_WEB_UA, &body, &blen, &meta,
               0, err, errcap)) {
      continue;
    }
    snprintf(setc, sizeof(setc), "%s", meta.set_cookie);
    probe_exchange(meta.status);
    boot_trace("百度扫码：换登录态 HTTP %d，%d 字节，Set-Cookie %d 字节",
               meta.status, (int)blen, (int)strlen(setc));
    bd_login_body(body, bduss, sizeof(bduss), stoken, sizeof(stoken));
  }
  /* The service's own sentence, kept for the page: 310005 means the ticket was
   * already spent or the code had expired, and that is a different instruction
   * than "the session was not accepted". */
  bd_login_msg(body, note, sizeof(note));
  if(!bduss[0] && body && blen) {
    keep_raw(body, blen);
  }
  free(body);
  if(!setc[0] && !bduss[0] && !note[0]) {
    if(!err[0]) {
      snprintf(err, errcap, "换登录态没有响应");
    }
    return -1;
  }
  if(bduss[0]) {
    snprintf(cand[0], sizeof(cand[0]), "%s", setc);
    snprintf(pair, sizeof(pair), "BDUSS=%s", bduss);
    cookie_jar_put(cand[0], sizeof(cand[0]), pair);
    if(stoken[0]) {
      snprintf(pair, sizeof(pair), "STOKEN=%s", stoken);
      cookie_jar_put(cand[0], sizeof(cand[0]), pair);
    }
    /* Second candidate: the credentials alone. The jar is what pan.baidu.com
     * expects, but a stripped cookie is what this service has accepted
     * historically, and one extra request settles it. */
    snprintf(cand[1], sizeof(cand[1]), "BDUSS=%s%s%s", bduss,
             stoken[0] ? "; STOKEN=" : "", stoken[0] ? stoken : "");
  } else {
    /* No body credential: fall back to the header, which is where a browser
     * would have got it from. */
    snprintf(cand[0], sizeof(cand[0]), "%s", setc);
  }

  for(i = 0; i < 2; i++) {
    if(!strstr(cand[i], "BDUSS=")) {
      continue;
    }
    memset(s, 0, sizeof(*s));
    snprintf(s->cookie, sizeof(s->cookie), "%.6800s", cand[i]);
    s->valid = 1;
    werr[0] = 0;
    if(!bd_whoami(s, werr, sizeof(werr))) {
      /* Nothing is reported as a login before the service has named the
       * account, so the page and the queue can trust `valid` from here on. */
      if(bd_save(s)) {
        snprintf(err, errcap,
                 "扫码成功但写 baidu-cookie.txt 失败（数据目录不可写）");
        return -1;
      }
      boot_trace("百度扫码：换到会话（候选 %d，%d 字节）", i + 1,
                 (int)strlen(s->cookie));
      return 0;
    }
    boot_trace("百度扫码：候选 %d 未被接受（%.160s）", i + 1, werr);
  }
  if(!strstr(cand[0], "BDUSS=") && !strstr(cand[1], "BDUSS=")) {
    if(note[0]) {
      snprintf(err, errcap, "百度没换出会话：%.220s", note);
    } else {
      snprintf(err, errcap,
               "换登录态的响应里没有 BDUSS（Set-Cookie %d 字节），扫码未生效",
               (int)strlen(setc));
    }
    return -1;
  }
  snprintf(err, errcap, "扫到了，但百度没认这个会话：%.280s", werr);
  return -1;
}

/* A number that may arrive quoted.
 *
 * channel_v is written by an internal service and the types are not stable
 * between endpoints: the same field is a number in one answer and "1" in the
 * next. json_int reads only real JSON numbers, so a quoted status came back as
 * the default and every branch below missed - a scan that had been confirmed
 * would sit there looking unconfirmed until a timer called it expired. */
static long long
json_digit(const json_value *v, long long dflt) {
  const char *s;

  if(!v) {
    return dflt;
  }
  if(v->type == JSON_NUMBER) {
    return json_int(v, dflt);
  }
  s = json_str(v, NULL);
  if(s && (s[0] == '-' || (s[0] >= '0' && s[0] <= '9'))) {
    return atoll(s);
  }
  return dflt;
}

int
bd_qr_poll(const char *sign, const char *jar, bd_session *s, int read_ms,
           char *err, size_t errcap) {
  char url[1000];
  char jerr[120];
  char cv[600];
  char *body = NULL;
  size_t blen = 0;
  http_result meta;
  json_value *v;
  json_value *cvj;
  const char *cvs;
  const char *val;
  long long tt = (long long)time(NULL) * 1000;
  long long code;
  long long st;

  if(!sign || !sign[0]) {
    snprintf(err, errcap, "没有扫码 sign");
    return -1;
  }
  snprintf(url, sizeof(url),
           BD_PASSPORT "/channel/unicast?channel_id=%s&tpl=netdisk&gid=%s"
           "&callback=&apiver=v3&tt=%lld&_=%lld",
           sign, bd_qr_gid(), tt, tt);
  probe_poll();
  if(fetch_n(url, jar && jar[0] ? jar : NULL, BD_WEB_UA, &body, &blen, &meta,
             read_ms > 0 ? read_ms : BD_QR_POLL_READ_MS, err, errcap)) {
    /* Giving up first is the normal case here, not a failure: nothing has
     * happened on the channel yet. Reported as a plain "not yet" so the page
     * keeps polling instead of painting an error under a working QR code. */
    if(strstr(err, "读取超时")) {
      return BD_QR_WAITING;
    }
    return -1;
  }
  v = json_parse(body, jerr, sizeof(jerr));
  free(body);
  if(!v) {
    snprintf(err, errcap, "扫码状态的返回不是 JSON（HTTP %d）：%.80s", meta.status,
             jerr);
    return -1;
  }
  code = json_digit(json_get(v, "errno"), -1);
  probe_errno((int)code);
  /* 1 is "the channel has no event yet". -1 turns up the same way before the
   * sign has been touched at all. Neither deserves a message - the QR code on
   * screen is still perfectly good. */
  if(code == 1 || code == -1) {
    json_free(v);
    return BD_QR_WAITING;
  }
  cvs = json_str(json_get(v, "channel_v"), NULL);
  if(code != 0 || !cvs || !cvs[0]) {
    snprintf(err, errcap, "查询扫码状态失败（errno=%lld %.80s）", code,
             json_str(json_get(v, "errmsg"), ""));
    json_free(v);
    return -1;
  }
  /* channel_v is a JSON document handed back as a string, so it is parsed a
   * second time rather than pattern-matched: the status and the credential sit
   * in it together and a substring search would find a BDUSS inside "v" the
   * same way it finds "status". */
  snprintf(cv, sizeof(cv), "%s", cvs);
  json_free(v);
  cvj = json_parse(cv, jerr, sizeof(jerr));
  if(!cvj) {
    snprintf(err, errcap, "channel_v 不是 JSON：%.100s", cv);
    return -1;
  }
  st = json_digit(json_get(cvj, "status"), -1);
  val = json_str(json_get(cvj, "v"), NULL);
  probe_status((int)st, val && val[0]);
  /* The confirm tap is the *appearance of a ticket in v*, and nothing else.
   *
   * The status number was the wrong thing to wait for, twice. First the build
   * waited for status 2, which this service never sends, and sat on "已扫码"
   * forever. Then it accepted 0 - which is what the captures show - and a scan
   * that had been confirmed still ended up as "二维码已过期", because whatever
   * number this endpoint really uses for the tap, it was not one of the two.
   * The ticket's presence is the signal that survives that guesswork: v is
   * empty while the code waits, a scanned-then-abandoned channel reports status
   * 1 with nothing in it, and the confirm answer carries a value there. So any
   * non-empty v is taken to qrbdusslogin; the status is only used for wording
   * (1 = scanned, 3/4 = the phone backed out) and for the failure message.
   *
   * Nothing here is a login until qr_exchange has bought a real session with
   * that ticket, and it is spent by the first attempt. The length bound is only
   * there to keep an echoed "1" from being spent as a ticket: a real one is 32
   * characters. */
  if(val && val[0] && strlen(val) >= 16 && strlen(val) <= 200) {
    int twex = qr_exchange(val, jar, s, err, errcap);

    json_free(cvj);
    /* BD_QR_FAILED, not -1: an exchange that came back without a usable
     * session is a conclusion, not a hiccup. Retrying it would just spend the
     * same consumed ticket again, three times, against a service that counts. */
    return twex ? BD_QR_FAILED : BD_QR_OK;
  }
  json_free(cvj);
  switch(st) {
    case 1:
      return BD_QR_SCANNED;
    case 3:
    case 4: /* cancelled on the phone: the sign is dead either way */
      return BD_QR_EXPIRED;
    default:
      /* Includes 0 with no ticket, which is a channel that has an event it will
       * not hand over yet. Waiting is right; the timer decides when to stop. */
      return BD_QR_WAITING;
  }
}

/* ------------------------------------------------------- the scan waiter */

/* How long a scan is worth waiting on. The service expires the QR long before
 * this; the number is only here so a waiter that nobody ever answers stops. */
#define BD_QR_LIFETIME_S 240

/* How long to keep saying "已扫码" after the phone has scanned but never
 * confirmed. The code itself dies after a couple of minutes, and a channel that
 * was scanned and then abandoned answers "nothing yet" forever - without this
 * the page would sit on a hint telling the user to tap a button that is no
 * longer connected to anything. */
#define BD_QR_CONFIRM_WAIT_S 120

/* The state below belongs to whichever scan was started last. `gen` is what
 * makes a superseded waiter harmless: it checks that it is still the current
 * one before publishing anything, and exits without touching the state. */
static int g_qr_state = BD_QR_IDLE;
static int g_qr_gen;
static char g_qr_sign[224];
static char g_qr_err[400];
static bd_session g_qr_sess;

static void
qr_publish(int gen, int state, const bd_session *s, const char *err) {
  pthread_mutex_lock(&g_qr_lock);
  if(gen == g_qr_gen) {
    g_qr_state = state;
    if(s) {
      g_qr_sess = *s;
    }
    if(err) {
      snprintf(g_qr_err, sizeof(g_qr_err), "%s", err);
    }
  }
  pthread_mutex_unlock(&g_qr_lock);
}

static int
qr_current(int gen) {
  int live;

  pthread_mutex_lock(&g_qr_lock);
  live = (gen == g_qr_gen);
  pthread_mutex_unlock(&g_qr_lock);
  return live;
}

/* Waits, then reports. Runs until the phone answers, the sign dies, or someone
 * starts the next scan. Every exit publishes a state first, so the page never
 * has to guess why nothing is happening. */
static void *
qr_worker(void *arg) {
  int gen = (int)(intptr_t)arg;
  char sign[224];
  /* Snapshotted once: a new scan on the request thread replaces the jar, and a
   * waiter that has been superseded must not carry the next scan's BAIDUID to
   * the previous channel. */
  char jar[BD_COOKIE_MAX];
  char err[400];
  int shaky = 0;
  time_t deadline;
  time_t scanned_at = 0;
  bd_session s;

  pthread_mutex_lock(&g_qr_lock);
  snprintf(sign, sizeof(sign), "%s", g_qr_sign);
  snprintf(jar, sizeof(jar), "%s", g_qr_jar);
  pthread_mutex_unlock(&g_qr_lock);
  deadline = time(NULL) + BD_QR_LIFETIME_S;

  while(qr_current(gen)) {
    int rc;

    memset(&s, 0, sizeof(s));
    err[0] = 0;
    rc = bd_qr_poll(sign, jar, &s, BD_QR_POLL_READ_MS, err, sizeof(err));
    if(!qr_current(gen)) {
      break;                  /* superseded: publish nothing over the new scan */
    }
    if(rc == BD_QR_WAITING || rc == BD_QR_SCANNED) {
      if(rc == BD_QR_SCANNED) {
        if(!scanned_at) {
          scanned_at = time(NULL);
          boot_trace("百度扫码：通道说已扫码，等确认");
        }
        qr_publish(gen, BD_QR_SCANNED, NULL, NULL);
        /* Scanned and then abandoned: say the code is spent instead of leaving
         * the hint up for four minutes. The message names the reason, because
         * "二维码已过期" on a phone that just tapped 确认 reads as if the tap was
         * rejected - and there is nothing left to try when it is phrased that
         * way. */
        if(time(NULL) - scanned_at > BD_QR_CONFIRM_WAIT_S) {
          char why[200];

          snprintf(why, sizeof(why),
                   "扫到了，但 %d 秒内没等到「确认登录」，码已经作废",
                   BD_QR_CONFIRM_WAIT_S);
          boot_trace("百度扫码：%s", why);
          qr_publish(gen, BD_QR_EXPIRED, NULL, why);
          break;
        }
      }
      if(time(NULL) > deadline) {
        char why[200];

        snprintf(why, sizeof(why), "这张码放了 %d 秒没人扫，已经作废",
                 BD_QR_LIFETIME_S);
        boot_trace("百度扫码：%s", why);
        qr_publish(gen, BD_QR_EXPIRED, NULL, why);
        break;
      }
      continue;
    }
    if(rc == BD_QR_OK) {
      boot_trace("百度扫码：登录完成");
      qr_publish(gen, BD_QR_OK, &s, NULL);
      break;
    }
    if(rc == BD_QR_EXPIRED) {
      boot_trace("百度扫码：通道说这张码失效了");
      qr_publish(gen, BD_QR_EXPIRED, NULL,
                 "百度说这张码已经失效（手机取消，或码本身过期）");
      break;
    }
    if(rc == BD_QR_FAILED) {
      qr_publish(gen, BD_QR_FAILED, NULL, err);
      break;
    }
    /* A transport hiccup is not a dead QR code. The usual cause is a wait that
     * ended a hair before the service answered, and that fixes itself; two
     * retries cost nothing next to telling the user his code is broken. */
    if(shaky++ < 2) {
      boot_trace("百度扫码：重试第 %d 次（%.120s）", shaky, err);
      continue;
    }
    qr_publish(gen, BD_QR_FAILED, NULL, err);
    break;
  }
  return NULL;
}

int
bd_qr_bg_start(const char *sign) {
  pthread_attr_t at;
  pthread_t th;
  int gen;

  if(!sign || !sign[0]) {
    return -1;
  }
  pthread_mutex_lock(&g_qr_lock);
  gen = ++g_qr_gen;
  snprintf(g_qr_sign, sizeof(g_qr_sign), "%s", sign);
  g_qr_state = BD_QR_WAITING;
  g_qr_err[0] = 0;
  memset(&g_qr_sess, 0, sizeof(g_qr_sess));
  pthread_mutex_unlock(&g_qr_lock);
  /* Before the thread starts, so the first poll of the new scan cannot land a
   * status on the previous scan's numbers. */
  probe_reset();

  pthread_attr_init(&at);
  /* Detached: nobody joins it, and a scan nobody finished must not keep the
   * process alive. The stack is for the session and the JSON parse, not for a
   * download, so half a megabyte is plenty. */
  pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&at, 512 * 1024);
  if(pthread_create(&th, &at, qr_worker, (void *)(intptr_t)gen)) {
    pthread_attr_destroy(&at);
    qr_publish(gen, BD_QR_FAILED, NULL, "起不了后台线程，改用粘贴 Cookie");
    return -1;
  }
  pthread_attr_destroy(&at);
  boot_trace("百度扫码：后台等待已启动（sign %d 字节）", (int)strlen(sign));
  return 0;
}

void
bd_qr_bg_stop(void) {
  pthread_mutex_lock(&g_qr_lock);
  g_qr_gen++;                   /* the running waiter now sees a stale gen */
  g_qr_state = BD_QR_IDLE;
  g_qr_err[0] = 0;
  pthread_mutex_unlock(&g_qr_lock);
}

int
bd_qr_bg_fetch(bd_session *s, char *err, size_t errcap) {
  int rc;

  pthread_mutex_lock(&g_qr_lock);
  rc = g_qr_state;
  if(s) {
    *s = g_qr_sess;
  }
  /* Both terminal states carry a sentence now: "expired" without a reason is
   * indistinguishable from a tap that was rejected, and that is the report this
   * whole round started from. */
  if(err && errcap) {
    if(rc == BD_QR_FAILED || rc == BD_QR_EXPIRED) {
      snprintf(err, errcap, "%s", g_qr_err);
    } else {
      err[0] = 0;
    }
  }
  pthread_mutex_unlock(&g_qr_lock);
  return rc;
}

/* ------------------------------------------------------------------ calls */

int
bd_whoami(bd_session *s, char *err, size_t cap) {
  json_value *root = NULL;

  if(bd_call(s, "/rest/2.0/xpan/nas?method=uinfo&app_id=" BD_APP_ID, &root,
             err, cap)) {
    return -1;
  }
  {
    const char *name = json_str(json_get(root, "netdisk_name"), NULL);

    if(!name || !name[0]) {
      name = json_str(json_get(root, "baidu_name"), NULL);
    }
    if(name && name[0]) {
      snprintf(s->nickname, sizeof(s->nickname), "%.60s", name);
    }
  }
  json_free(root);

  /* Quota is display data: a failure here must not make a working login look
   * broken, so it is fetched separately and silently ignored. */
  root = NULL;
  if(bd_call(s, "/api/quota?checkfree=1&checkexpire=1&app_id=" BD_APP_ID, &root,
             err, cap) == 0) {
    s->total_bytes = json_int(json_get(root, "total"), 0);
    s->used_bytes = json_int(json_get(root, "used"), 0);
    json_free(root);
  }
  s->verified = 1;
  bd_save(s);
  return 0;
}

int
bd_list(const bd_session *s, const char *dir, int start, int size,
        bd_entry *out, int cap, int *total, char *err, size_t errcap) {
  char enc[BD_PATH_MAX * 3];
  char path[2048];
  json_value *root = NULL;
  const json_value *list;
  int n;
  int i;

  if(total) {
    *total = -1;
  }
  if(!out || cap <= 0) {
    snprintf(err, errcap, "列表缓冲区无效");
    return -1;
  }
  if(url_enc(dir && dir[0] ? dir : "/", enc, sizeof(enc), 1) < 0) {
    snprintf(err, errcap, "目录路径太长");
    return -1;
  }
  if(size <= 0 || size > 1000) {
    size = 1000;
  }
  snprintf(path, sizeof(path),
           "/rest/2.0/xpan/file?method=list&dir=%s&start=%d&limit=%d&web=web"
           "&app_id=" BD_APP_ID,
           enc, start < 0 ? 0 : start, size);
  if(bd_call(s, path, &root, err, errcap)) {
    return -1;
  }
  list = json_get(root, "list");
  n = json_count(list);
  if(n < 0) {
    n = 0;
  }
  if(n > cap) {
    n = cap;
  }
  for(i = 0; i < n; i++) {
    const json_value *e = json_at(list, i);
    const char *name = json_str(json_get(e, "server_filename"), NULL);
    const char *full = json_str(json_get(e, "path"), NULL);
    long long size_bytes = json_int(json_get(e, "size"), 0);
    long long fsid = json_int(json_get(e, "fs_id"), 0);

    memset(&out[i], 0, sizeof(out[i]));
    snprintf(out[i].fsid, sizeof(out[i].fsid), "%lld", fsid);
    if(full && full[0]) {
      snprintf(out[i].path, sizeof(out[i].path), "%.500s", full);
    } else {
      /* An entry without a path is undownloadable, and the listing is the only
       * place the path comes from. Rebuild it rather than ship a row that fails
       * at download time with "参数错误". */
      path_join(dir, name ? name : "", out[i].path, sizeof(out[i].path));
    }
    if(name && name[0]) {
      snprintf(out[i].name, sizeof(out[i].name), "%.250s", name);
    } else {
      snprintf(out[i].name, sizeof(out[i].name), "%.250s",
               path_name(out[i].path));
    }
    out[i].is_dir = (int)json_int(json_get(e, "isdir"), 0);
    out[i].size = out[i].is_dir ? 0 : size_bytes;
    out[i].updated_at = json_int(json_get(e, "server_mtime"), 0);
  }
  /* The xpan listing is cursor based and does not report a total. -1 means
   * "unknown", and the caller pages until it gets a short page. */
  {
    long long t = json_int(json_get(root, "total"), -1);

    if(total) {
      *total = (int)t;
    }
  }
  json_free(root);
  return n;
}

static int
mint_once(const bd_session *s, const char *enc, int dlna, char *url, size_t cap,
          char *err, size_t errcap) {
  char path[2048];
  json_value *root = NULL;
  const json_value *list;
  const char *link = NULL;

  /* `origin=dlna` is the flavour an old download client asked for, and it is
   * also the one this endpoint is watched on: a burst of dlna mints is what
   * 31119/31329 ("hit black userlist, hit illeage dlna") is about. The plain
   * form is what a cookie session is supposed to use; the dlna form is kept as
   * a fallback because a link that resolves at all is worth more than a tidy
   * request. */
  snprintf(path, sizeof(path),
           "/api/filemetas?target=%%5B%%22%s%%22%%5D&dlink=1&web=5%s"
           "&app_id=" BD_APP_ID,
           enc, dlna ? "&origin=dlna" : "");
  if(bd_call(s, path, &root, err, errcap)) {
    return -1;
  }
  /* Two shapes for the same thing, depending on how the file was named. Asked
   * by path the answer is `info`; the fs_id form answers `list`. */
  list = json_get(root, "info");
  if(json_count(list) <= 0) {
    list = json_get(root, "list");
  }
  if(json_count(list) > 0) {
    link = json_str(json_get(json_at(list, 0), "dlink"), NULL);
  }
  if(!link || !link[0]) {
    json_free(root);
    snprintf(err, errcap, "百度没有给出下载地址（可能没有权限或文件已删除）");
    return -1;
  }
  snprintf(url, cap, "%.2000s", link);
  json_free(root);
  return 0;
}

/* One path to one link. The path is the only identity a queued task stores,
 * because an fs_id is a numeric string that a restored queue would read as a
 * quark fid.
 *
 * `force_dlna` 0 prefers the plain form and falls back to dlna only when the
 * plain request yields no link at all; 1 asks for dlna directly. `used_dlna`
 * reports which one produced the link, so a caller that gets a 403 from the CDN
 * can try the other flavour before it calls the file undownloadable. */
static int
mint_link(const bd_session *s, const char *file_path, int force_dlna, char *url,
          size_t cap, int *used_dlna, char *err, size_t errcap) {
  char enc[BD_PATH_MAX * 3];
  char plain_err[300];

  if(url && cap) {
    url[0] = 0;
  }
  if(used_dlna) {
    *used_dlna = 0;
  }
  if(!file_path || file_path[0] != '/') {
    snprintf(err, errcap, "百度文件路径必须以 / 开头");
    return -1;
  }
  if(url_enc(file_path, enc, sizeof(enc), 1) < 0) {
    snprintf(err, errcap, "文件路径太长");
    return -1;
  }
  if(force_dlna) {
    if(mint_once(s, enc, 1, url, cap, err, errcap)) {
      return -1;
    }
    if(used_dlna) {
      *used_dlna = 1;
    }
    return 0;
  }
  plain_err[0] = 0;
  if(mint_once(s, enc, 0, url, cap, plain_err, sizeof(plain_err)) == 0) {
    return 0;
  }
  if(mint_once(s, enc, 1, url, cap, err, errcap) == 0) {
    if(used_dlna) {
      *used_dlna = 1;
    }
    return 0;
  }
  /* Neither worked: report the plain attempt, which is the one that says what
   * is wrong with the path rather than what is wrong with the flavour. */
  snprintf(err, errcap, "%s", plain_err[0] ? plain_err : "换直链失败");
  return -1;
}

int
bd_direct(const bd_session *s, const char *file_path, char *url, size_t cap,
          char *err, size_t errcap) {
  /* No lock here: bd_call takes it. Holding it around this would deadlock the
   * moment bd_call tried to take it again. */
  return mint_link(s, file_path, 0, url, cap, NULL, err, errcap);
}

int
bd_direct_fresh(const char *file_path, char *url, size_t cap, int *used_dlna,
                char *err, size_t errcap) {
  bd_session s;

  /* Reads the stored session on the calling thread, then mints through bd_call.
   * The read is a file open plus a memcpy, and the queue holds the only writer
   * off until its own copy is published. */
  bd_load(&s);
  return mint_link(&s, file_path, 0, url, cap, used_dlna, err, errcap);
}

/* The classic PCS download endpoint: Cookie auth, no sign parameter of its
 * own. It answers 302 with a Location on a *.baidupcs.com edge, and that
 * redirect carries its own short-lived signature. Used as the fallback for
 * networks where every /api/filemetas dlink comes back 403 31362 "sign
 * error" - the same account, cookie and UA fetch the same file through here
 * without complaint, so the refusal is about that signed host, not the file.
 * `path` is the same "/dir/name" identity the queue already stores. */
int
bd_classic_url(const char *file_path, char *url, size_t cap, char *err,
               size_t errcap) {
  char enc[BD_PATH_MAX * 3];
  int n;

  if(url && cap) {
    url[0] = 0;
  }
  if(!file_path || file_path[0] != '/') {
    snprintf(err, errcap, "百度文件路径必须以 / 开头");
    return -1;
  }
  if(url_enc(file_path, enc, sizeof(enc), 1) < 0) {
    snprintf(err, errcap, "文件路径太长");
    return -1;
  }
  n = snprintf(url, cap,
               "https://d.pcs.baidu.com/rest/2.0/pcs/file"
               "?method=download&app_id=" BD_APP_ID "&path=%s",
               enc);
  if(n < 0 || (size_t)n >= cap) {
    snprintf(err, errcap, "经典通道地址过长");
    return -1;
  }
  return 0;
}

/* The other flavour, for a caller whose link was refused by the CDN. */
int
bd_direct_fresh_dlna(const char *file_path, char *url, size_t cap, char *err,
                     size_t errcap) {
  bd_session s;

  bd_load(&s);
  return mint_link(&s, file_path, 1, url, cap, NULL, err, errcap);
}

/* Prints whatever an API path answers, as-is. Not prettified on purpose: when
 * a field name turns out to be wrong, the raw answer is what makes it obvious.
 * Unlike bd_call this does not interpret errno at all - the point is to see
 * the bytes even when they describe a refusal. */
static int
probe_locked(const bd_session *s, const char *path, char *out, size_t cap,
             char *err, size_t errcap) {
  char url[2048];
  http_result meta;
  char *body = NULL;
  size_t n;

  if(out && cap) {
    out[0] = 0;
  }
  if(!s || !s->valid || !s->cookie[0]) {
    snprintf(err, errcap, "还没有登录百度账号，先粘贴 cookie 或扫码");
    return -1;
  }
  if(!path || path[0] != '/') {
    snprintf(err, errcap, "接口路径必须以 / 开头");
    return -1;
  }
  snprintf(url, sizeof(url), "%s%.1600s", BD_HOST, path);
  if(fetch(url, s->cookie, BD_API_UA, &body, &meta, err, errcap)) {
    keep_raw(NULL, 0);
    snprintf(g_err, sizeof(g_err), "%.260s", err);
    return -1;
  }
  keep_raw(body, body ? strlen(body) : 0);
  n = body ? strlen(body) : 0;
  if(n >= cap) {
    n = cap ? cap - 1 : 0;
  }
  if(out && n) {
    memcpy(out, body, n);
    out[n] = 0;
  }
  if(meta.status != 200) {
    snprintf(err, errcap, "HTTP %d", meta.status);
    free(body);
    return -1;
  }
  free(body);
  return 0;
}

int
bd_probe(const bd_session *s, const char *path, char *out, size_t cap,
         char *err, size_t errcap) {
  int rc;

  pthread_mutex_lock(&g_call_lock);
  rc = probe_locked(s, path, out, cap, err, errcap);
  pthread_mutex_unlock(&g_call_lock);
  return rc;
}

/* ------------------------------------------------------------------- walk */

int
bd_walk(const bd_session *s, const char *pdir, const char *root_name,
        int depth_limit, bd_visit_cb cb, void *ctx, int *visited, char *err,
        size_t errcap) {
  /* An explicit stack rather than recursion: a deep tree on a console thread
   * with request headers already in the frame is a bad place to recurse, and a
   * pending list is what makes the depth limit expressible. */
  typedef struct {
    char path[BD_PATH_MAX];
    char rel[BD_NAME_MAX * 4];
    int depth;
  } pending;
  pending *stack;
  int sp = 0;
  int cap = 64;
  int seen = 0;
  int failed = 0;
  bd_entry *page;

  if(visited) {
    *visited = 0;
  }
  stack = (pending *)malloc((size_t)cap * sizeof(*stack));
  page = (bd_entry *)malloc(200 * sizeof(*page));
  if(!stack || !page) {
    free(stack);
    free(page);
    snprintf(err, errcap, "内存不足");
    return -1;
  }
  snprintf(stack[0].path, sizeof(stack[0].path), "%.500s",
           (pdir && pdir[0]) ? pdir : "/");
  /* The walked root contributes its own name as the first segment, so a file
   * directly inside the folder you picked lands under a folder named after it
   * instead of loose in the destination. */
  if(root_name && root_name[0]) {
    snprintf(stack[0].rel, sizeof(stack[0].rel), "%.900s", root_name);
  } else {
    stack[0].rel[0] = 0;
  }
  stack[0].depth = 0;
  sp = 1;

  while(sp > 0) {
    char cur[BD_PATH_MAX];
    char currel[sizeof(stack[0].rel)];
    int depth;
    int start = 0;

    sp--;
    depth = stack[sp].depth;
    snprintf(cur, sizeof(cur), "%.500s", stack[sp].path);
    snprintf(currel, sizeof(currel), "%.900s", stack[sp].rel);

    for(;;) {
      int n = bd_list(s, cur, start, 200, page, 200, NULL, err, errcap);
      int i;

      if(n < 0) {
        failed = 1;
        break;
      }
      for(i = 0; i < n; i++) {
        if(page[i].is_dir) {
          if(depth + 1 > depth_limit) {
            /* Stopping silently here produces a download that looks complete
             * and is not, so it is a failure. */
            snprintf(err, errcap, "目录层级超过 %d 层（%.200s），没有继续深入",
                     depth_limit, page[i].name);
            failed = 1;
            break;
          }
          if(sp >= cap) {
            pending *ns;

            cap *= 2;
            ns = (pending *)realloc(stack, (size_t)cap * sizeof(*stack));
            if(!ns) {
              snprintf(err, errcap, "内存不足");
              failed = 1;
              break;
            }
            stack = ns;
          }
          snprintf(stack[sp].path, sizeof(stack[sp].path), "%.500s",
                   page[i].path);
          if(currel[0]) {
            snprintf(stack[sp].rel, sizeof(stack[sp].rel), "%.400s/%.400s",
                     currel, page[i].name);
          } else {
            snprintf(stack[sp].rel, sizeof(stack[sp].rel), "%.900s",
                     page[i].name);
          }
          stack[sp].depth = depth + 1;
          sp++;
        } else {
          if(cb && cb(ctx, &page[i], currel)) {
            failed = 1;
            /* The callback owns the explanation; overwriting `err` here would
             * also mean snprintf-ing onto its own source buffer. */
            if(!err[0]) {
              snprintf(err, errcap, "回调中止");
            }
            break;
          }
          seen++;
        }
      }
      if(failed) {
        break;
      }
      /* A short page is the end of the directory; the listing reports no
       * total, so this is the only stopping rule that works. */
      if(n < 200) {
        break;
      }
      start += n;
    }
    if(failed) {
      break;
    }
  }
  free(stack);
  free(page);
  if(visited) {
    *visited = seen;
  }
  return failed ? -1 : 0;
}

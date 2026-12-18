#pragma once

#include <stddef.h>

/* The Baidu Netdisk client: session storage, directory listing, direct links.
 *
 * Same shape as quark.h and for the same reason - there is no public
 * documentation for the cookie-session endpoints either. Unlike Quark, Baidu
 * *does* publish an official OAuth API, but it is closed to personal
 * developers, so the only road left is the one the web client itself uses:
 * a BDUSS session against pan.baidu.com. Everything below was read out of
 * OpenList's drivers/baidu_netdisk and confirmed against BaiduPCS-Go, which
 * downloads at the same speed as the official client on an SVIP account.
 *
 * Two things in here are load-bearing and easy to get wrong:
 *
 * 1. The User-Agent is not decoration. The listing wants a browser-ish
 *    "pan.baidu.com"; a file link answers 403 to anything but "netdisk".
 *    Swapping them produces a 403 with an empty body and no clue.
 * 2. 31119 and 31329 are not transient failures. They mean the account or the
 *    request shape has been put on Baidu's black list, and retrying deepens the
 *    mark. They are reported once and never retried. */

/* A BDUSS session is long: the web client sends 600-900 bytes, and STOKEN
 * alone can run past 200. Sized like QUARK_COOKIE_MAX for the same reason. */
#define BD_COOKIE_MAX 7000
#define BD_FSID_MAX 32
#define BD_NAME_MAX 256
/* A baidu path is "/我的视频/xxx.mp4" - deep trees exist, and the path is the
 * identity a download is minted from, so it cannot be clipped. */
#define BD_PATH_MAX 512
#define BD_URL_MAX 2048

/* The web client's app id. Every pan.baidu.com endpoint carries it, and a
 * request without one is answered as if the caller were a scraper. */
#define BD_APP_ID "250528"

/* "pan.baidu.com" is what the official link path and the listing want. It is a
 * *host name*, not a version string: Baidu compares it literally. */
#define BD_API_UA "pan.baidu.com"

/* What a download has to be fetched with, and the opposite value to the above.
 * A link minted by /api/filemetas is served only to the netdisk client; the
 * browser UA, or pan.baidu.com, is answered 403. */
#define BD_DL_UA "netdisk"

/* Business codes that mean "the session is gone". 111 is the web client's, -6
 * is what the older PCS endpoints answer, and the 2001x family comes from the
 * xpan endpoints. */
#define BD_CODE_NEED_LOGIN 111
#define BD_CODE_PCS_NEED_LOGIN (-6)
#define BD_CODE_XPAN_NO_SESSION 20012
#define BD_CODE_XPAN_NEED_LOGIN 20016

/* Nothing about these two is recoverable: the account has been flagged for
 * looking like a third-party DLNA client. The message is reported verbatim so
 * the user knows to stop, and no caller retries. */
#define BD_CODE_BLACKLIST_A 31119
#define BD_CODE_BLACKLIST_B 31329

typedef struct {
  char cookie[BD_COOKIE_MAX];
  char nickname[64];
  long long total_bytes;
  long long used_bytes;
  int valid;              /* a cookie is stored */
  int verified;           /* the service accepted it at least once */
} bd_session;

typedef struct {
  char fsid[BD_FSID_MAX];
  char name[BD_NAME_MAX];
  /* The full path, because /api/filemetas takes a path and because a baidu
   * download has to store something that survives a restart. The fs_id is not
   * usable for that: it is a numeric string that reads as a quark fid. */
  char path[BD_PATH_MAX];
  int is_dir;
  long long size;
  long long updated_at;   /* unix seconds, 0 when absent */
} bd_entry;

/* Stores the data directory used for baidu-cookie.txt. Call once at start-up. */
int bd_init(const char *data_dir);

int bd_load(bd_session *s);
int bd_save(const bd_session *s);
void bd_logout(void);

/* The last listing or probe failure, for whichever surface wants to show it. */
const char *bd_last_raw(void);
const char *bd_last_error(void);

/* Accepts whatever a user pastes: a bare "BDUSS=...; STOKEN=...", a full
 * "Cookie: ..." header line, or a whole request header block. Rejects input
 * that obviously is not a session instead of storing rubbish that fails later
 * with a misleading 403. */
int bd_set_cookie(const char *raw, bd_session *s, char *err, size_t cap);

/* Comma-separated names of the cookies in `cookie`, values omitted. Display
 * data: seeing "BDUSS,STOKEN" proves the paste arrived. */
int bd_cookie_keys(const char *cookie, char *out, size_t cap, int *count);

/* Scan login, in two calls because the phone is in the middle of it.
 *
 * The one structural difference from quark: baidu hands back an *image URL*,
 * not the text the QR encodes, so bd_qr_new returns something the page drops
 * straight into <img src> and nothing is drawn or encoded on this side.
 *
 * The waiting happens on a thread of its own, not inside the HTTP request.
 * /channel/unicast is a long poll: untouched it says nothing for thirty
 * seconds, and the console's web server answers one request at a time, so a
 * request-thread poll both starves every other request and loses the race with
 * the browser's own timeout. bd_qr_bg_start launches the waiter; the page polls
 * a cached answer and always gets one in microseconds.
 *
 * On BD_QR_OK the session handed back has been verified against the service and
 * saved, so no second confirmation call is needed.
 *
 * What the channel says after the confirm tap is a *ticket*, not a BDUSS: the
 * unconfirmed scan is status 1, the tap is status 0 with a one-shot value, and
 * that value only becomes a session at /v3/login/main/qrbdusslogin - with the
 * cookie jar from bd_qr_new's getqrcode call. bd_qr_poll does that exchange
 * itself so no caller can store the ticket by mistake.
 *
 * The ticket's *presence* is the signal, not the status number. The numbers are
 * second-hand: 0 on the confirm is what the captures show, but a build that
 * waited for exactly 2 sat on "已扫码" forever on the console, so the check is
 * "channel_v carries a v" and the status is only used for the wording. */
#define BD_QR_IDLE (-1)   /* nothing is being waited on */
#define BD_QR_WAITING 0
#define BD_QR_SCANNED 1   /* phone scanned, waiting for the confirm tap */
#define BD_QR_OK 2
#define BD_QR_EXPIRED 3
#define BD_QR_FAILED (-2) /* transport/protocol failure, message in err */

int bd_qr_new(char *imgurl, size_t urlcap, char *sign, size_t signcap,
              char *err, size_t errcap);
/* `read_ms` bounds one wait; 0 means the stock 30 s. `jar` is the cookie jar
 * captured by bd_qr_new - both the channel and the exchange want it.
 * Returns a BD_QR_* code or -1 with err set. Called from the waiter thread,
 * never from a request. */
int bd_qr_poll(const char *sign, const char *jar, bd_session *s, int read_ms,
               char *err, size_t errcap);

/* The waiter. start replaces any waiter already running; stop drops it (logout,
 * or a manual cookie paste, which must not be overwritten by a late scan).
 * fetch returns the cached code immediately and copies the session when there
 * is one - it never blocks on the network. */
int bd_qr_bg_start(const char *sign);
void bd_qr_bg_stop(void);
int bd_qr_bg_fetch(bd_session *s, char *err, size_t errcap);

/* What the channel has actually said so far.
 *
 * Every status number and every field name in this flow was inferred from
 * someone else's implementation, and "扫码失败" with nothing else in hand costs
 * a whole rebuild-and-reinstall to diagnose - twice already. The waiter records
 * the envelope it saw; the poll response carries it to the page, so a report of
 * "scan does not work" arrives with the evidence attached.
 *
 * Counts, not timestamps: the page only has to tell "the channel never said
 * anything" (polls high, last_status -1) from "it said the code was scanned and
 * then went quiet" (last_status 1, saw_ticket 0). */
typedef struct {
  int polls;           /* how many waits have been asked of the channel */
  int last_errno;      /* errno of the last unicast answer, -1 when unknown */
  int last_status;     /* status inside channel_v, -1 when it was unreadable */
  int saw_ticket;      /* a non-empty v was seen at least once */
  int exchanged;       /* that ticket was taken to qrbdusslogin */
  int exchange_http;   /* its HTTP status, 0 when the exchange never ran */
  long long elapsed_s; /* seconds since this scan was started */
} bd_qr_probe;

void bd_qr_probe_get(bd_qr_probe *p);

/* The QR image itself, fetched by this process during bd_qr_new and handed to
 * the page from /api/baidu/qr.png.
 *
 * The page cannot point <img src> at passport.baidu.com: on the console that
 * load fails while the same request from here succeeds, because the browser and
 * this ELF do not share a TLS stack or a cookie jar. Returns NULL until a scan
 * has been started. */
const char *bd_qr_png(size_t *len);
const char *bd_qr_png_type(void);

/* Asks the service who we are. Fills nickname and quota when it can. */
int bd_whoami(bd_session *s, char *err, size_t cap);

/* One page of a directory. `dir` is "/" for the root. Returns the number of
 * entries written, or -1 with err set. `start` is a zero-based offset, not a
 * page number: the xpan listing is offset/limit, unlike quark's page/size. */
int bd_list(const bd_session *s, const char *dir, int start, int size,
            bd_entry *out, int cap, int *total, char *err, size_t errcap);

/* Exchanges one path for a downloadable URL. */
int bd_direct(const bd_session *s, const char *path, char *url, size_t cap,
              char *err, size_t errcap);

/* Thread-safe one-shot direct link for the download queue's lazy minting.
 *
 * Loads the stored session and returns a link for `path`. A download thread
 * calls this right before it starts a baidu file, so a file that waited hours
 * behind other downloads is never handed an expired signature. Serialised on an
 * internal lock, because the HTTP layer underneath uses shared scratch buffers.
 * Returns 0 with `url` filled, or -1 with `err` set.
 *
 * `used_dlna` (may be NULL) reports which request flavour produced the link:
 * the plain one is preferred, the dlna one is a fallback. A caller that gets a
 * 403 from the CDN can ask for the other flavour before giving up. */
int bd_direct_fresh(const char *path, char *url, size_t cap, int *used_dlna,
                    char *err, size_t errcap);

/* The dlna flavour, asked for explicitly. Used when the CDN refused a link
 * minted the plain way - one file in a folder answering 403 while the plain
 * form works is exactly the shape that made this necessary. */
int bd_direct_fresh_dlna(const char *path, char *url, size_t cap, char *err,
                         size_t errcap);

/* The classic PCS download endpoint for `path` (Cookie auth, 302 to a
 * baidupcs.com edge). The fallback when the filemetas signed link is answered
 * 403 31362 "sign error" on a given network; the caller hands this URL to the
 * HTTP layer, which follows the redirect and keeps the Range header. */
int bd_classic_url(const char *path, char *url, size_t cap, char *err,
                   size_t errcap);

/* Calls an arbitrary API path and copies the raw body out, truncated. This is
 * the debugging surface, and it earns its place more than quark_probe does:
 * every field name in this file was inferred from someone else's
 * implementation, so when a listing comes back empty the useful question is
 * "what did Baidu actually answer". */
int bd_probe(const bd_session *s, const char *path, char *out, size_t cap,
             char *err, size_t errcap);

/* Walks a directory tree breadth-first and calls back for every file found.
 * Mirrors quark_walk, including the meaning of `pdir`: the callback's pdir is
 * the relative path of the directory holding the file, always including the
 * walked root's display name, so a download can rebuild the tree on disk. */
typedef int (*bd_visit_cb)(void *ctx, const bd_entry *e, const char *pdir);

int bd_walk(const bd_session *s, const char *pdir, const char *root_name,
            int depth_limit, bd_visit_cb cb, void *ctx, int *visited,
            char *err, size_t errcap);

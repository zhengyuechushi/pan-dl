#include "bdqrb.h"

#include <ctype.h>
#include <string.h>

/* A real BDUSS is around 190 characters; the ticket handed out by the channel
 * is 32. The threshold is what separates them, so it is deliberately well
 * above 32 and well below a real session. */
#define BD_BODY_BDUSS_MIN 64
#define BD_BODY_STOKEN_MIN 16

/* Overflow is not worth a special case: every caller passes a buffer three
 * times the size of a real session, so a value that does not fit is a malformed
 * body. Truncating it and reporting "no BDUSS" is safer than handing back half
 * a credential. */
static int
put_ch(char *out, size_t cap, size_t *o, char ch) {
  if(*o + 1 < cap) {
    out[(*o)++] = ch;
    return 1;
  }
  return 0;
}

/* Copies the value of the first `"key": "<value>"` that is long enough to be
 * real. Both quote characters are accepted, and the three escapes that a
 * JSONP body actually uses (&quot; &#39; &amp;) are folded while copying -
 * a value is allowed to run into one of them. */
static int
value_of(const char *body, const char *key, char *out, size_t cap,
         size_t minlen) {
  const char *p = body;
  size_t klen = strlen(key);

  if(out && cap) {
    out[0] = 0;
  }
  if(!body || !key || !klen || !out || cap < 2) {
    return -1;
  }
  while((p = strstr(p, key)) != NULL) {
    const char *q = p + klen;
    char quote;
    size_t o = 0;

    p = q;
    /* "bdusssign" and "bduss_..." are different keys; a key ends where the
     * name does. */
    if(*q && (isalnum((unsigned char)*q) || *q == '_')) {
      continue;
    }
    /* The key is quoted too, so its closing quote sits between the name and the
     * colon in every real body ("'bduss':", "\"bduss\":"). */
    if(*q == '"' || *q == '\'') {
      q++;
    }
    while(*q == ' ' || *q == '\t') {
      q++;
    }
    if(*q != ':' && *q != '=') {
      continue;
    }
    q++;
    while(*q == ' ' || *q == '\t') {
      q++;
    }
    if(*q != '"' && *q != '\'') {
      continue;
    }
    quote = *q++;
    while(*q && *q != quote) {
      if(*q == '\\' && q[1]) {
        q++;
        /* \" \\ \/ are quoting noise; anything else keeps both characters,
         * because a credential can legitimately contain a backslash. */
        if(*q == '"' || *q == '\'' || *q == '/' || *q == '\\') {
          if(!put_ch(out, cap, &o, *q)) {
            out[o] = 0;
            return -1;
          }
        } else {
          if(!put_ch(out, cap, &o, '\\') || !put_ch(out, cap, &o, *q)) {
            out[o] = 0;
            return -1;
          }
        }
        q++;
        continue;
      }
      if(!strncmp(q, "&quot;", 6)) {
        if(!put_ch(out, cap, &o, '"')) {
          out[o] = 0;
          return -1;
        }
        q += 6;
        continue;
      }
      if(!strncmp(q, "&#39;", 5)) {
        if(!put_ch(out, cap, &o, '\'')) {
          out[o] = 0;
          return -1;
        }
        q += 5;
        continue;
      }
      if(!strncmp(q, "&amp;", 5)) {
        if(!put_ch(out, cap, &o, '&')) {
          out[o] = 0;
          return -1;
        }
        q += 5;
        continue;
      }
      if(!put_ch(out, cap, &o, *q)) {
        out[o] = 0;
        return -1;
      }
      q++;
    }
    if(out && cap) {
      out[o] = 0;
    }
    /* An empty or 32-character value is the ticket, or a field that only looks
     * like the one wanted. Keep scanning rather than returning it. */
    if(o >= minlen) {
      return 0;
    }
  }
  if(out && cap) {
    out[0] = 0;
  }
  return -1;
}

/* The netdisk token out of stokenList. Every service gets its own stoken and
 * they all live in that one array; only the netdisk# entry is useful here, and
 * picking the first entry instead - which is tb# - is a mistake that looks
 * like a server-side permission bug. */
static int
netdisk_token(const char *body, char *out, size_t cap) {
  const char *p = body;

  if(out && cap) {
    out[0] = 0;
  }
  if(!body || !out || cap < 8) {
    return -1;
  }
  while((p = strstr(p, "netdisk#")) != NULL) {
    size_t o = 0;

    p += 8;
    while(*p && (isalnum((unsigned char)*p)) && o + 1 < cap) {
      out[o++] = *p++;
    }
    out[o] = 0;
    if(o >= BD_BODY_STOKEN_MIN) {
      return 0;
    }
    if(!*p) {
      break;
    }
  }
  out[0] = 0;
  return -1;
}

int
bd_login_msg(const char *body, char *out, size_t cap) {
  return value_of(body, "msg", out, cap, 1);
}

int
bd_login_body(const char *body, char *bduss, size_t bcap, char *stoken,
              size_t tokcap) {
  int have_bduss;

  if(bduss && bcap) {
    bduss[0] = 0;
  }
  if(stoken && tokcap) {
    stoken[0] = 0;
  }
  if(!body) {
    return -1;
  }
  have_bduss = value_of(body, "bduss", bduss, bcap, BD_BODY_BDUSS_MIN);
  if(stoken && tokcap) {
    if(netdisk_token(body, stoken, tokcap)) {
      value_of(body, "stoken", stoken, tokcap, BD_BODY_STOKEN_MIN);
    }
  }
  return have_bduss;
}

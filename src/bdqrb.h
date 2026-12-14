#pragma once

#include <stddef.h>

/* Pulls the real credentials out of the scan-login response body.
 *
 * passport.baidu.com/v3/login/main/qrbdusslogin answers 200 with a
 * pseudo-JSONP document:
 *
 *   bd__cbs__xxx({'no': '0', ..., 'data': {'session': {'bduss': '...',
 *              'stokenList': '["tb#...","netdisk#<64 hex>",...]'}}})
 *
 * Three shapes of quoting turn up in the wild - single quotes with \&quot;
 * inside the escaped string, plain double quotes, and a backslash before every
 * & - and JSON.parse/json_parse refuse all but one of them. The two values
 * that matter also sit four levels down, inside `data.session`. So the body is
 * scanned for the keys instead of parsed as a document.
 *
 * `bduss` is the real, long credential from session.bduss. It is NOT the
 * 32-character value the channel hands over after the confirm tap: that one is
 * a one-shot ticket, and storing it as a BDUSS produces a login that reports
 * success and then answers -6 to every call. Values shorter than a real BDUSS
 * are therefore skipped, which is what makes that mix-up impossible here.
 *
 * `stoken` is the netdisk-specific token from stokenList (falling back to
 * session.stoken). Some endpoints need it; the REST listing does not.
 *
 * Returns 0 when a BDUSS was found, -1 otherwise. Neither value is ever
 * logged - this file's caller writes them to disk and nothing else.
 */
int bd_login_body(const char *body, char *bduss, size_t bcap, char *stoken,
                  size_t tokcap);

/* The service's own explanation, out of errInfo.msg / message. It is worth
 * showing verbatim: "验证信息已过期，请重新验证" (310005) and "该二维码已失效"
 * are telling the user two different things, and the alternative on screen is
 * "扫码未生效", which says neither. Returns 0 when a message was found. */
int bd_login_msg(const char *body, char *out, size_t cap);

/* Unit tests for the scan-login body reader.
 *
 * This is the step that decides whether a scan becomes a usable session, and it
 * cannot be exercised on the console without somebody holding a phone. The
 * service answers with a pseudo-JSONP document whose quoting differs between
 * deployments, so the parser is written against the shapes seen in the wild
 * rather than against one captured sample.
 *
 * The case that matters most is the last one: the 32-character ticket the
 * channel hands over after the confirm tap must never be mistaken for a BDUSS.
 * A session built from it looks logged in and answers -6 to everything. */

#include "bdqrb.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond, what)                                                    \
  do {                                                                       \
    if(!(cond)) {                                                            \
      printf("FAIL %s (line %d): %s\n", what, __LINE__, #cond);              \
      failures++;                                                            \
    }                                                                        \
  } while(0)

/* Long enough to clear the real-BDUSS threshold, and shaped like one: base64
 * with a ~ in the middle, which is where a naive tokenizer gives up. */
#define REAL_BDUSS                                                            \
  "ZJUGlZV2plaXl2UzlFbVZ4VE5vTU95cWVQZlllUjVYQlNqVG56YUM2TVRBREZySVFBQUFBJCQA" \
  "AAAAAAAAAAEAAACWl2oPMVE4NMTqtcS1r9fTx~IAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" \
  "AAAAAAAAAAAAAAAAAAAAAAAAAABNzCWsTcwlrSn"

/* The ticket: 32 characters, no underscores, no tilde. */
#define TICKET "Qm9ndXMtVGlja2V0LUZvci1UZXN0aW5n"

#define NETDISK_TOKEN                                                         \
  "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"

/* Shape 1: what the browser path actually receives - single quotes, a
 * backslash before every &, and stokenList escaped with &quot;. */
static const char SINGLE_QUOTED[] =
    "bd__cbs__raxv3h({'no': '0', 'msg': '', 'code': '110000',"
    " 'data': {'u': 'https:\\/\\/passport.baidu.com\\/',"
    " 'session': {'version': 'v3', 'bduss': '" REAL_BDUSS "',"
    " 'ptoken': 'cHh4eHh4eHh4eHh4eHh4eHh4eHh4',"
    " 'stoken': 'c2hvcnQtc3Rva2VuLXRlc3Q=',"
    " 'stokenList': '[\\&quot;tb#deadbeef\\&quot;,\\&quot;netdisk#" NETDISK_TOKEN
    "\\&quot;,\\&quot;pp#cafe\\&quot;]'}}})";

/* Shape 2: plain JSON with double quotes, the shape a proxy or a future
 * deployment returns. */
static const char DOUBLE_QUOTED[] =
    "{\"errno\":0,\"data\":{\"session\":{\"bduss\":\"" REAL_BDUSS "\","
    "\"stokenList\":\"[\\\"tb#deadbeef\\\",\\\"netdisk#" NETDISK_TOKEN
    "\\\"]\"}}}";

/* Shape 3: the ticket alone, plus an empty bdusssign decoy before it. Nothing
 * in here is a session, and the reader has to say so. */
static const char TICKET_ONLY[] =
    "bd__cbs__x({'data': {'bdusssign': '', 'session': {'bduss': '" TICKET "'}}})";

/* Shape 4: an error body. */
static const char ERROR_BODY[] =
    "bd__cbs__x({'no': '1', 'msg': '登录失败', 'data': {}})";

/* The failure body exactly as the live service sends it today: mostly double
 * quoted, but with 'data' in single quotes - which is why every JSON parser in
 * this program refuses it. Used to prove the reader invents no BDUSS from an
 * empty session, and that the service's own sentence survives. */
static const char EXPIRED[] =
    "{\"errInfo\":{\"no\": \"310005\",\"msg\":\"验证信息已过期，请重新验证\"},"
    "\"code\": \"310005\",\"message\": \"验证信息已过期，请重新验证\","
    "'data': {\"u\": \"\",\"bdusssign\": \"\",\"session\": {\"version\": \"v3\","
    "\"bduss\": \"\",\"ptoken\": \"\",\"stoken\": \"\",\"stokenList\": \"\"}}}";

static void
expect_ok(const char *body, const char *what) {
  char bduss[600];
  char stoken[220];
  int rc = bd_login_body(body, bduss, sizeof(bduss), stoken, sizeof(stoken));

  if(rc) {
    printf("FAIL %s: no BDUSS found\n", what);
    failures++;
    return;
  }
  if(strcmp(bduss, REAL_BDUSS)) {
    printf("FAIL %s: bduss is not the one in the body (%d bytes)\n", what,
           (int)strlen(bduss));
    failures++;
  }
  if(strcmp(stoken, NETDISK_TOKEN)) {
    printf("FAIL %s: stoken is '%s', want the netdisk# entry\n", what, stoken);
    failures++;
  }
}

int
main(void) {
  char bduss[600];
  char stoken[220];

  expect_ok(SINGLE_QUOTED, "single quoted jsonp");
  expect_ok(DOUBLE_QUOTED, "double quoted json");

  /* The ticket is 32 characters and the threshold is 64: a body that only
   * carries the ticket must be rejected rather than stored. */
  CHECK(bd_login_body(TICKET_ONLY, bduss, sizeof(bduss), stoken, sizeof(stoken))
            != 0,
        "the 32-character ticket is not accepted as a BDUSS");
  CHECK(!bduss[0], "rejected body leaves no partial value behind");

  CHECK(bd_login_body(ERROR_BODY, bduss, sizeof(bduss), stoken, sizeof(stoken))
            != 0,
        "an error body has no session");

  /* The body the service actually sends when the ticket has been spent or the
   * code expired. Its session is empty, so nothing may come out of it; the
   * sentence is what the page needs, because "过期" and "不认" are different
   * instructions to the user. */
  CHECK(bd_login_body(EXPIRED, bduss, sizeof(bduss), stoken, sizeof(stoken)) != 0,
        "an empty session yields no BDUSS");
  CHECK(!bduss[0], "the empty session leaves no value behind");
  CHECK(!bd_login_msg(EXPIRED, stoken, sizeof(stoken)) &&
            !strcmp(stoken, "验证信息已过期，请重新验证"),
        "the service message is surfaced verbatim");

  /* A stokenList without a netdisk entry falls back to session.stoken rather
   * than to the first entry (tb#), which belongs to another service. */
  {
    static const char NO_NETDISK[] =
        "{\"data\":{\"session\":{\"bduss\":\"" REAL_BDUSS "\","
        "\"stoken\":\"ZmFsbGJhY2stc3Rva2Vu\","
        "\"stokenList\":\"tb#deadbeef,pp#cafe\"}}}";

    CHECK(!bd_login_body(NO_NETDISK, bduss, sizeof(bduss), stoken,
                         sizeof(stoken)),
          "body without netdisk still yields the bduss");
    CHECK(!strcmp(stoken, "ZmFsbGJhY2stc3Rva2Vu"),
          "falls back to session.stoken, not the first stokenList entry");
  }

  /* Attributes and other keys must not confuse the scan: uuid and netdisk_name
   * both contain characters the key test has to skip over. */
  {
    static const char NOISY[] =
        "{\"netdisk_name\":\"tester\",\"uuid\":\"abc\","
        "\"bduss_sign\":\"\",\"bduss\":\"" REAL_BDUSS "\"}";

    CHECK(!bd_login_body(NOISY, bduss, sizeof(bduss), stoken, sizeof(stoken)),
          "noisy body yields the bduss");
    CHECK(!strcmp(bduss, REAL_BDUSS), "noisy body does not shift the value");
    CHECK(!stoken[0], "no stoken in the body leaves the token empty");
  }

  if(failures) {
    printf("%d check(s) failed\n", failures);
    return 1;
  }
  printf("bdbody: all checks passed\n");
  return 0;
}

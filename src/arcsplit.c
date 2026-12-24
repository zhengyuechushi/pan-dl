#include "arcsplit.h"

#include <stdio.h>
#include <string.h>

static int
lower_c(unsigned char c) {
  return (c >= 'A' && c <= 'Z') ? (int)(c + ('a' - 'A')) : (int)c;
}

static int
ends_ci(const char *s, const char *lit) {
  size_t n = strlen(s);
  size_t m = strlen(lit);
  size_t i;

  if(n < m) {
    return 0;
  }
  for(i = 0; i < m; i++) {
    if(lower_c((unsigned char)s[n - m + i]) != (int)(unsigned char)lit[i]) {
      return 0;
    }
  }
  return 1;
}

static int
ci_eq(const char *a, const char *lit, size_t n) {
  size_t i;

  for(i = 0; i < n; i++) {
    if(lower_c((unsigned char)a[i]) != (int)(unsigned char)lit[i]) {
      return 0;
    }
  }
  return 1;
}

static int
digits_parse(const char *s, size_t n) {
  int v = 0;
  size_t i;

  if(n == 0 || n > 6) {
    return -1;
  }
  for(i = 0; i < n; i++) {
    if(s[i] < '0' || s[i] > '9') {
      return -1;
    }
    v = v * 10 + (s[i] - '0');
  }
  return v;
}

int
arc_split_parse_name(const char *name, arc_split_info *out) {
  size_t n;
  size_t q;
  size_t p;
  size_t dlen;
  size_t stem;
  size_t i;
  int num;
  int has_part;

  if(!name || !out) {
    return ARC_SPLIT_NONE;
  }
  memset(out, 0, sizeof(*out));
  n = strlen(name);
  if(n < 5) {
    return ARC_SPLIT_NONE;
  }

  /* base.partNN.rar / partNN.rar */
  if(n > 4 && ends_ci(name, ".rar")) {
    stem = n - 4;
    q = stem;
    while(q > 0 && name[q - 1] >= '0' && name[q - 1] <= '9') {
      q--;
    }
    dlen = stem - q;
    p = 0;
    has_part = 0;
    if(q >= 5 && ci_eq(name + q - 5, ".part", 5)) {
      /* 带前缀：game.part01.rar */
      p = q - 5;
      has_part = 1;
    } else if(q == 4 && ci_eq(name, "part", 4)) {
      /* 无前缀：part01.rar，key 为空串 */
      p = 0;
      has_part = 1;
    }
    if(has_part) {
      if(dlen >= 1 && p < sizeof(out->key)) {
        num = digits_parse(name + q, dlen);
        if(num >= 1) {
          out->kind = ARC_SPLIT_PART;
          out->number = num;
          memcpy(out->key, name, p);
          out->key[p] = 0;
          return ARC_SPLIT_PART;
        }
      }
      /* 明确的 .part 样式但编号非法（part00 / partxx），不当作普通 .rar */
      return ARC_SPLIT_NONE;
    }
    /* 排除 game.partxx.rar 这类非法分卷命名 */
    for(i = 0; i + 5 < stem; i++) {
      if(ci_eq(name + i, ".part", 5)) {
        has_part = 1;
        break;
      }
    }
    if(has_part) {
      return ARC_SPLIT_NONE;
    }
    /* base.rar（旧式首卷候选） */
    if(stem > 0 && stem < sizeof(out->key)) {
      out->kind = ARC_SPLIT_OLD;
      out->number = 0;
      memcpy(out->key, name, stem);
      out->key[stem] = 0;
      return ARC_SPLIT_OLD;
    }
    return ARC_SPLIT_NONE;
  }

  /* base.rNN（旧式后续卷，NN 至少两位） */
  q = n;
  while(q > 0 && name[q - 1] >= '0' && name[q - 1] <= '9') {
    q--;
  }
  dlen = n - q;
  if(dlen >= 2 && q >= 2 && name[q - 2] == '.' &&
     (name[q - 1] == 'r' || name[q - 1] == 'R')) {
    p = q - 2;
    if(p > 0 && p < sizeof(out->key)) {
      num = digits_parse(name + q, dlen);
      if(num >= 0) {
        out->kind = ARC_SPLIT_OLD;
        out->number = num + 1;
        memcpy(out->key, name, p);
        out->key[p] = 0;
        return ARC_SPLIT_OLD;
      }
    }
  }

  /* base.NNN（7-Zip 等数字分卷） */
  if(dlen >= 2 && q >= 2 && name[q - 1] == '.') {
    p = q - 1;
    if(p > 0 && p < sizeof(out->key)) {
      num = digits_parse(name + q, dlen);
      if(num >= 1) {
        out->kind = ARC_SPLIT_NUM;
        out->number = num;
        memcpy(out->key, name, p);
        out->key[p] = 0;
        return ARC_SPLIT_NUM;
      }
    }
  }
  return ARC_SPLIT_NONE;
}

int
arc_split_base_is_archive(const char *base) {
  static const char *const exts[] = {
      ".7z",   ".zip",   ".zipx", ".rar", ".tar", ".gz",   ".tgz",
      ".tpz",  ".bz2",   ".bzip2", ".tbz", ".tbz2", ".xz",  ".txz",
      ".zst",  ".tzst",  ".lzma", ".pmd", ".cab",  ".arj", ".lzh",
      ".lha",  ".cpio",  ".xar",  ".xip", ".z",
  };
  size_t i;

  if(!base || !base[0]) {
    return 0;
  }
  for(i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
    if(ends_ci(base, exts[i])) {
      return 1;
    }
  }
  return 0;
}

static void
missing_msg(int kind, int expect, char *err, size_t cap) {
  if(!err || !cap) {
    return;
  }
  if(kind == ARC_SPLIT_OLD) {
    if(expect == 0) {
      snprintf(err, cap, "分卷不齐：队列缺少首个 .rar 卷");
    } else {
      snprintf(err, cap, "分卷不齐：队列缺少第 %d 卷（.r%02d）", expect,
               expect - 1);
    }
  } else if(kind == ARC_SPLIT_PART) {
    if(expect == 1) {
      snprintf(err, cap, "分卷不齐：队列缺少首个分卷（.part01.rar）");
    } else {
      snprintf(err, cap, "分卷不齐：队列缺少第 %d 卷（.part%02d.rar）", expect,
               expect);
    }
  } else {
    if(expect == 1) {
      snprintf(err, cap, "分卷不齐：队列缺少首个分卷（.001）");
    } else {
      snprintf(err, cap, "分卷不齐：队列缺少第 %d 卷（.%03d）", expect, expect);
    }
  }
}

int
arc_split_check_group(const char *cur_name, const char *const *names, int n,
                      char *err, size_t errcap, char *first, size_t firstcap,
                      int *out_count) {
  arc_split_info me;
  int start;
  int maxnum = -1;
  int expected;
  int i;
  int found;
  int count = 0;

  if(err && errcap) {
    err[0] = 0;
  }
  if(first && firstcap) {
    first[0] = 0;
  }
  if(out_count) {
    *out_count = 0;
  }
  if(!cur_name || !arc_split_parse_name(cur_name, &me)) {
    if(err && errcap) {
      snprintf(err, errcap, "不是可识别的分卷压缩包命名");
    }
    return -1;
  }
  start = (me.kind == ARC_SPLIT_OLD) ? 0 : 1;

  for(i = 0; i < n; i++) {
    arc_split_info it;

    if(!names[i] || !arc_split_parse_name(names[i], &it)) {
      continue;
    }
    if(it.kind == me.kind && strcmp(it.key, me.key) == 0 &&
       it.number > maxnum) {
      maxnum = it.number;
    }
  }
  if(maxnum < start) {
    missing_msg(me.kind, start, err, errcap);
    return -1;
  }
  for(expected = start; expected <= maxnum; expected++) {
    found = -1;
    for(i = 0; i < n; i++) {
      arc_split_info it;

      if(!names[i] || !arc_split_parse_name(names[i], &it)) {
        continue;
      }
      if(it.kind == me.kind && strcmp(it.key, me.key) == 0 &&
         it.number == expected) {
        found = i;
        break;
      }
    }
    if(found < 0) {
      missing_msg(me.kind, expected, err, errcap);
      return -1;
    }
    if(expected == start && first && firstcap) {
      snprintf(first, firstcap, "%s", names[found]);
    }
    count++;
  }
  if(out_count) {
    *out_count = count;
  }
  return 0;
}

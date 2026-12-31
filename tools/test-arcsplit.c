/* 0.17.8 分卷命名解析与队列齐全检查单测（纯函数，无外部依赖）。
 * 构建：zig cc -target x86_64-windows-gnu -Isrc tools/test-arcsplit.c src/arcsplit.c
 * 运行：test-arcsplit.exe */
#include <stdio.h>
#include <string.h>

#include "arcsplit.h"

static int g_pass;
static int g_fail;

#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    if(cond) {                                                                 \
      g_pass++;                                                                \
    } else {                                                                   \
      g_fail++;                                                                \
      printf("FAIL line %d: ", __LINE__);                                      \
      printf(__VA_ARGS__);                                                     \
      printf("\n");                                                            \
    }                                                                          \
  } while(0)

static void
test_parse(void) {
  arc_split_info it;

  CHECK(arc_split_parse_name("game.part01.rar", &it) == ARC_SPLIT_PART,
        "part01.rar kind");
  CHECK(it.kind == ARC_SPLIT_PART && it.number == 1 &&
            !strcmp(it.key, "game"),
        "part01.rar fields: %d %d %s", it.kind, it.number, it.key);

  CHECK(arc_split_parse_name("dir/游戏.Part1.RAR", &it) == ARC_SPLIT_PART &&
            it.number == 1 && !strcmp(it.key, "dir/游戏"),
        "大小写/中文路径 Part1.RAR: %d %s", it.number, it.key);

  CHECK(arc_split_parse_name("game.part012.rar", &it) == ARC_SPLIT_PART &&
            it.number == 12 && !strcmp(it.key, "game"),
        "part012.rar: %d", it.number);

  CHECK(arc_split_parse_name("game.rar", &it) == ARC_SPLIT_OLD &&
            it.number == 0 && !strcmp(it.key, "game"),
        "base .rar: %d %d %s", it.kind, it.number, it.key);

  CHECK(arc_split_parse_name("game.r00", &it) == ARC_SPLIT_OLD &&
            it.number == 1 && !strcmp(it.key, "game"),
        ".r00: %d %d %s", it.kind, it.number, it.key);
  CHECK(arc_split_parse_name("game.R12", &it) == ARC_SPLIT_OLD &&
            it.number == 13 && !strcmp(it.key, "game"),
        ".R12: %d %d %s", it.kind, it.number, it.key);

  CHECK(arc_split_parse_name("game.7z.001", &it) == ARC_SPLIT_NUM &&
            it.number == 1 && !strcmp(it.key, "game.7z"),
        "7z.001: %d %d %s", it.kind, it.number, it.key);
  CHECK(arc_split_parse_name("game.7z.012", &it) == ARC_SPLIT_NUM &&
            it.number == 12 && !strcmp(it.key, "game.7z"),
        "7z.012: %d %d %s", it.kind, it.number, it.key);
  CHECK(arc_split_parse_name("pack.zip.001", &it) == ARC_SPLIT_NUM &&
            it.number == 1 && !strcmp(it.key, "pack.zip"),
        "zip.001: %d %d %s", it.kind, it.number, it.key);
  CHECK(arc_split_parse_name("foo.001", &it) == ARC_SPLIT_NUM &&
            it.number == 1 && !strcmp(it.key, "foo"),
        "foo.001 解析但需 base 判定: %d", it.kind);

  CHECK(arc_split_parse_name("game.z01", &it) == ARC_SPLIT_ZIP &&
            it.number == 1 && !strcmp(it.key, "game"),
        ".z01: %d %d %s", it.kind, it.number, it.key);
  CHECK(arc_split_parse_name("dir/游戏.Z12", &it) == ARC_SPLIT_ZIP &&
            it.number == 12 && !strcmp(it.key, "dir/游戏"),
        ".Z12: %d %d %s", it.kind, it.number, it.key);
  CHECK(arc_split_parse_name("game.zip", &it) == ARC_SPLIT_ZIP &&
            it.number == 0 && !strcmp(it.key, "game"),
        ".zip 末卷: %d %d %s", it.kind, it.number, it.key);

  CHECK(arc_split_parse_name("movie.mp4", &it) == ARC_SPLIT_NONE,
        "mp4 非分卷");
  CHECK(arc_split_parse_name("game.rar.part", &it) == ARC_SPLIT_NONE,
        "rar.part 非分卷");
  CHECK(arc_split_parse_name("game.part00.rar", &it) == ARC_SPLIT_NONE,
        "part00 非分卷");
  CHECK(arc_split_parse_name("game.partxx.rar", &it) == ARC_SPLIT_NONE,
        "partxx 非分卷");
  CHECK(arc_split_parse_name("game.rar.1", &it) == ARC_SPLIT_NONE,
        "单数字 .1 非分卷");
  CHECK(arc_split_parse_name("", &it) == ARC_SPLIT_NONE, "空名");
}

static void
test_base(void) {
  CHECK(arc_split_base_is_archive("game.7z"), ".7z");
  CHECK(arc_split_base_is_archive("GAME.ZIP"), ".ZIP");
  CHECK(arc_split_base_is_archive("game.tar.gz"), "tar.gz");
  CHECK(arc_split_base_is_archive("game.rar"), ".rar");
  CHECK(!arc_split_base_is_archive("foo"), "foo 不是压缩包名");
  CHECK(!arc_split_base_is_archive("game.7z.vol"), "vol 不是压缩包名");
}

static void
test_group(void) {
  char err[160];
  char first[512];
  int count = 0;

  {
    const char *names[] = {"part01.rar", "part02.rar", "part03.rar"};
    CHECK(arc_split_check_group("part02.rar", names, 3, err, sizeof(err),
                                first, sizeof(first), &count) == 0 &&
              count == 3 && !strcmp(first, "part01.rar"),
          "part 1..3 齐全 count=%d first=%s", count, first);
  }
  {
    const char *names[] = {"part01.rar", "part02.rar", "part03.rar"};
    err[0] = 0;
    CHECK(arc_split_check_group("part01.rar", names, 3, err, sizeof(err),
                                first, sizeof(first), &count) == 0,
          "从首卷调用也齐全");
  }
  {
    const char *names[] = {"part01.rar", "part03.rar"};
    err[0] = 0;
    CHECK(arc_split_check_group("part01.rar", names, 2, err, sizeof(err),
                                first, sizeof(first), &count) == -1 &&
              strstr(err, "缺少第 2 卷") != NULL,
          "缺 part02: %s", err);
  }
  {
    const char *names[] = {"part02.rar"};
    err[0] = 0;
    CHECK(arc_split_check_group("part02.rar", names, 1, err, sizeof(err),
                                first, sizeof(first), &count) == -1 &&
              strstr(err, "缺少首个") != NULL,
          "只有 part02: %s", err);
  }
  {
    const char *names[] = {"foo.part01.rar", "foo.part02.rar",
                           "other.part02.rar"};
    CHECK(arc_split_check_group("foo.part01.rar", names, 3, err, sizeof(err),
                                first, sizeof(first), &count) == 0 &&
              count == 2 && !strcmp(first, "foo.part01.rar"),
          "忽略其它组: count=%d first=%s", count, first);
  }
  {
    const char *names[] = {"dir/game.part01.rar", "dir/game.part02.rar"};
    CHECK(arc_split_check_group("dir/game.part02.rar", names, 2, err,
                                sizeof(err), first, sizeof(first),
                                &count) == 0 &&
              !strcmp(first, "dir/game.part01.rar"),
          "带相对目录 first=%s", first);
  }
  {
    const char *names[] = {"game.rar", "game.r00", "game.r01"};
    CHECK(arc_split_check_group("game.rar", names, 3, err, sizeof(err), first,
                                sizeof(first), &count) == 0 &&
              count == 3 && !strcmp(first, "game.rar"),
          "旧式 .rar+r00+r01 count=%d first=%s", count, first);
  }
  {
    const char *names[] = {"game.rar", "game.r00", "game.r02"};
    err[0] = 0;
    CHECK(arc_split_check_group("game.r02", names, 3, err, sizeof(err), first,
                                sizeof(first), &count) == -1 &&
              strstr(err, ".r01") != NULL,
          "旧式缺 r01: %s", err);
  }
  {
    const char *names[] = {"game.r00"};
    err[0] = 0;
    CHECK(arc_split_check_group("game.r00", names, 1, err, sizeof(err), first,
                                sizeof(first), &count) == -1 &&
              strstr(err, "首个 .rar") != NULL,
          "旧式缺首卷: %s", err);
  }
  {
    const char *names[] = {"a.7z.001", "a.7z.002", "a.7z.003"};
    CHECK(arc_split_check_group("a.7z.002", names, 3, err, sizeof(err), first,
                                sizeof(first), &count) == 0 &&
              count == 3 && !strcmp(first, "a.7z.001"),
          "7z.001..003 count=%d first=%s", count, first);
  }
  {
    const char *names[] = {"a.7z.001", "a.7z.003"};
    err[0] = 0;
    CHECK(arc_split_check_group("a.7z.001", names, 2, err, sizeof(err), first,
                                sizeof(first), &count) == -1 &&
              strstr(err, ".002") != NULL,
          "7z 缺 002: %s", err);
  }
  {
    const char *names[] = {"part01.rar"};
    CHECK(arc_split_check_group("part01.rar", names, 1, err, sizeof(err),
                                first, sizeof(first), &count) == 0 &&
              count == 1,
          "单卷分卷命名（WinRAR 单卷 part1）也视为齐全，由 helper 判定");
  }
  {
    const char *names[] = {"PPSA30553.z01", "PPSA30553.z02",
                           "PPSA30553.z03", "PPSA30553.zip"};
    CHECK(arc_split_check_group("PPSA30553.zip", names, 4, err, sizeof(err),
                                first, sizeof(first), &count) == 0 &&
              count == 4 && !strcmp(first, "PPSA30553.zip"),
          "分卷 ZIP 齐全 count=%d first=%s", count, first);
    CHECK(arc_split_check_group("PPSA30553.z02", names, 4, err, sizeof(err),
                                first, sizeof(first), &count) == 0 &&
              count == 4 && !strcmp(first, "PPSA30553.zip"),
          "从 .z02 调用也齐全 first=%s", first);
  }
  {
    const char *names[] = {"game.z01", "game.z02"};
    err[0] = 0;
    CHECK(arc_split_check_group("game.z01", names, 2, err, sizeof(err), first,
                                sizeof(first), &count) == -1 &&
              strstr(err, "缺少最后一个 .zip 卷") != NULL,
          "分卷 ZIP 缺末卷: %s", err);
  }
  {
    const char *names[] = {"game.z01", "game.z03", "game.zip"};
    err[0] = 0;
    CHECK(arc_split_check_group("game.zip", names, 3, err, sizeof(err), first,
                                sizeof(first), &count) == -1 &&
              strstr(err, ".z02") != NULL,
          "分卷 ZIP 缺 .z02: %s", err);
  }
}

int
main(void) {
  test_parse();
  test_base();
  test_group();
  printf("\n结果：通过 %d 项，失败 %d 项\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}

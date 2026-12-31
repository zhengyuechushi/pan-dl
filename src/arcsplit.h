#pragma once

#include <stddef.h>

/* 0.17.8 分卷压缩包命名解析与队列齐全检查（纯函数，供 dl.c 与单测使用）。
 *
 * 支持四种在 PS5 游戏分享里常见的分卷命名：
 *   base.part01.rar / base.part1.rar    （新式 RAR 分卷，首卷编号 1）
 *   base.rar + base.r00 + base.r01 ...  （旧式 RAR 分卷，首卷 .rar 编号 0）
 *   base.7z.001 / base.zip.001 ...      （7-Zip 等数字分卷，首卷编号 1）
 *   base.z01/base.z02... + base.zip     （0.25.1 WinZip 分卷 ZIP：.zNN 编号
 *                                        从 1 起，末卷 .zip 记编号 0；单独
 *                                        .zip 是否算分卷由队列里有无 .zNN 判定） */

#define ARC_SPLIT_NONE 0
#define ARC_SPLIT_PART 1
#define ARC_SPLIT_OLD 2
#define ARC_SPLIT_NUM 3
#define ARC_SPLIT_ZIP 4

typedef struct {
  int kind;          /* ARC_SPLIT_* */
  int number;        /* 旧式 .rar 为 0，.rNN 为 NN+1；其余首卷为 1；分卷 ZIP
                        .zNN 为 NN，末卷 .zip 为 0 */
  char key[512];     /* 同组分卷共用的前缀（含任务名里的相对目录） */
} arc_split_info;

/* 解析明确的显式分卷命名（.partNN.rar / .rNN / .NNN / .zNN）；普通 .rar 返回
 * ARC_SPLIT_OLD 且 number=0，普通 .zip 返回 ARC_SPLIT_ZIP 且 number=0。
 * 不是分卷命名返回 ARC_SPLIT_NONE。 */
int arc_split_parse_name(const char *name, arc_split_info *out);

/* .NNN 分卷的 base 是否常见压缩包扩展名（避免把普通 foo.001 当压缩包）。 */
int arc_split_base_is_archive(const char *base);

/* 检查 names 中属于 cur_name 同组的卷号是否从首卷起连续且无缺号。
 * 返回 0 齐全（out_count=卷数，first 填首卷完整名），-1 不齐（err 填原因）。 */
int arc_split_check_group(const char *cur_name, const char *const *names,
                          int n, char *err, size_t errcap, char *first,
                          size_t firstcap, int *out_count);

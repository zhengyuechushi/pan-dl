#pragma once

#include <stddef.h>

/* 0.19.0 待机保持：存储分类与 M.2 原始挂载映射。
 *
 * 待机时能继续读写的盘只有两种：
 *   - 内置存储 /data；
 *   - M.2 扩展存储：显示路径是沙盒视图 /mnt/ext1，但待机时系统会卸掉沙盒，
 *     真正一直挂着的是原始挂载 /mnt/original_m2。所以真正的读写要换成原始
 *     挂载路径，而落盘的设置、队列和页面显示仍保留 /mnt/ext1。
 *
 * USB（/mnt/usbN）和其他未识别的挂载一律按“非安全盘”处理：待机前必须
 * 暂停任务并关闭文件（ps5-baidupan 实测：开着 USB 文件进深度睡眠会让主机
 * 唤醒卡死）。 */

/* /mnt/original_m2 是否为目录（M.2 已挂载且原始挂载可见）。 */
int storage_m2_available(void);

/* 路径是否落在 M.2 两种视图（/mnt/ext1 或 /mnt/original_m2）之下。 */
int storage_is_m2_dir(const char *path);

/* 把显示路径映射成真正读写用的路径：/mnt/ext1 → /mnt/original_m2（仅当原始
 * 挂载可用）。不需要映射时原样返回 path；需要映射时写入 buf 并返回 buf。 */
const char *storage_io(const char *path, char *buf, size_t cap);

/* 该目录是否位于待机时可继续的存储（/data，或原始挂载可用的 M.2）。 */
int storage_is_safe(const char *dir);

/* 该目录所在的盘此刻是否已经挂好、可以继续读写（用 opendir 判断）。用于
 * 唤醒后等待 USB/M.2 重新挂载再恢复任务。 */
int storage_dir_ready(const char *dir);
